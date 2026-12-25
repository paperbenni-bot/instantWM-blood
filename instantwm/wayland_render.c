/*
 * wayland_render.c - wl_shm buffers, GLES2 scene renderer (shaders, textures, capture FBO).
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"
#include <drm_fourcc.h>
#include <math.h>

/* Render geometry helpers (wayland_core.c). */
void wmwl_transform_point(int32_t transform, double area_w, double area_h,
                          double x, double y, double *ox, double *oy);
int32_t wmwl_transform_invert(int32_t transform);
int32_t wmwl_transform_swaps(int32_t transform);

/* One parent refresh period at 60 Hz. Presentation is paced at half of it:
 * a frame that arrives sooner is left dirty and shown on the next tick. */
#define WM_HOST_FRAME_NS 16666666ull
/* A frame callback that has not arrived by then is treated as lost, so a
 * misbehaving parent can never freeze the nested output. */
#define WM_HOST_FRAME_TIMEOUT_NS 100000000ull


/* ------------------------------------------------------------------------- */
/* shm buffers                                                                */
/* ------------------------------------------------------------------------- */

static void buffer_free(WmwlBuffer *b);

/* Whether a surface still holds `b` as its current, held-back or previous
 * content. A wl_buffer resource owns its WmwlBuffer while the resource is
 * alive; after the client destroys the resource the WmwlBuffer must stay
 * alive until the last surface reference is dropped, because the surface
 * keeps composing the cached texture until a new buffer is attached. */
static int buffer_surface_referenced(WmwlBuffer *b) {
    WmwlSurface *s;
    wl_list_for_each(s, &g_host.surfaces, link) {
        if (s->buffer == b || s->held_prev == b || s->pending_buffer == b
            || s->sub_pending_attach_buffer == b || s->sub_cached_buffer == b)
            return 1;
    }
    return 0;
}


/* Free a resource-less buffer once nothing references it any more. */
static void buffer_maybe_free(WmwlBuffer *b) {
    if (b == NULL || b->resource != NULL) return;
    if (buffer_surface_referenced(b)) return;
    buffer_free(b);
}

/* Release an unreferenced client-destroyed buffer after a staged/cached
 * subsurface reference was dropped. */
void buffer_maybe_free_orphan(WmwlBuffer *b) {
    if (b != NULL) buffer_maybe_free(b);
}

/* Tell the client it may reuse the buffer. It stays attached to the surface
 * (which keeps composing our cached texture) until the client attaches a new
 * one: clearing the surface's buffer here made windows blink out between the
 * release and the next commit - very visible with single-buffered clients
 * (GTK4/ghostty reuses one wl_buffer for every frame). */
void buffer_send_release(WmwlBuffer *b) {
    if (b == NULL) return;
    if (!b->busy) {
        /* A client-destroyed (orphan) buffer stays alive while a surface
         * still shows it, and is freed once the surface drops it. */
        buffer_maybe_free(b);
        return;
    }
    b->busy = 0;
    NESTED_DEBUG("buffer release buf=%p resource=%p\n", (void *)b, (void *)b->resource);
    if (b->resource != NULL) wl_buffer_send_release(b->resource);
    else buffer_maybe_free(b);
}

/* Drop one surface's reference to `b` (the caller has already cleared the
 * surface field). Sends the outstanding release when the resource is still
 * alive; a destroyed resource leaves the cached texture to be freed here once
 * no surface refers to it. */
void buffer_drop_surface_ref(WmwlBuffer *b, WmwlSurface *s) {
    if (b == NULL) return;
    if (b->attached_to == s) b->attached_to = NULL;
    if (b->resource == NULL) {
        b->busy = 0;
        buffer_maybe_free(b);
        return;
    }
    if (b->busy) {
        b->busy = 0;
        NESTED_DEBUG("buffer release buf=%p resource=%p\n", (void *)b, (void *)b->resource);
        wl_buffer_send_release(b->resource);
    }
}

static void buffer_gl_free(WmwlBuffer *b) {
    if (b->tex != 0 && g_host.gl_ready) {
        glDeleteTextures(1, &b->tex);
    }
    b->tex = 0;
    b->tex_valid = 0;
}

static void pool_unref(WmwlShmPool *pool) {
    if (pool == NULL) return;
    pool->refs--;
    if (pool->refs <= 0) {
        if (pool->data != NULL && pool->size > 0) munmap(pool->data, pool->size);
        if (pool->fd >= 0) close(pool->fd);
        free(pool);
    }
}

/* Free a buffer whose wl_buffer resource is gone and whose last surface
 * reference was dropped. */
static void buffer_free(WmwlBuffer *b) {
    buffer_gl_free(b);
    dmabuf_buffer_cleanup(b);
    wl_list_remove(&b->link);
    WmwlShmPool *pool = b->pool;
    free(b);
    pool_unref(pool);
}

void buffer_resource_destroy(struct wl_resource *res) {
    WmwlBuffer *b = wl_resource_get_user_data(res);
    if (b == NULL) return;
    NESTED_DEBUG("buffer destroy buf=%p\n", (void *)b);
    b->resource = NULL;
    b->busy = 0;
    /* The client destroyed the wl_buffer after (or while) it was attached.
     * Keep the WmwlBuffer and its cached texture alive for every surface that
     * still references it - the last committed content stays on screen until
     * a new buffer is attached - and free it when the last reference drops. */
    buffer_maybe_free(b);
}

static void buffer_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

const struct wl_buffer_interface buffer_impl = {
    .destroy = buffer_destroy_req,
};

static void shm_pool_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

/* Runs on both the destroy request and client disconnect. */
static void shm_pool_resource_destroy(struct wl_resource *res) {
    WmwlShmPool *pool = wl_resource_get_user_data(res);
    pool_unref(pool);
}

/* Whether [offset, offset + stride*height) stays inside the pool mapping.
 * Shared by create_buffer and the render/copy paths (a pool can be resized
 * after its buffers were created), and mirrored by a pure Blood helper that
 * the native test compares against the C hook. */
int shm_buffer_fits(size_t pool_size, int32_t offset, int32_t stride, int32_t height) {
    if (offset < 0 || stride <= 0 || height <= 0) return 0;
    size_t off = (size_t)offset;
    size_t len = (size_t)stride * (size_t)height;
    if (len / (size_t)stride != (size_t)height) return 0; /* overflow */
    return off <= pool_size && len <= pool_size - off;
}

static void shm_pool_create_buffer(struct wl_client *client, struct wl_resource *res,
                                  uint32_t id, int32_t offset, int32_t width, int32_t height,
                                  int32_t stride, uint32_t format) {
    WmwlShmPool *pool = wl_resource_get_user_data(res);
    if (pool == NULL) return;
    if (width <= 0 || height <= 0
        || width > WM_MAX_BUFFER_DIM || height > WM_MAX_BUFFER_DIM
        || (int64_t)width * (int64_t)height > WM_MAX_BUFFER_PIXELS) {
        wl_resource_post_error(res, WL_SHM_ERROR_INVALID_STRIDE, "invalid buffer size");
        return;
    }
    /* 64-bit comparison: width * 4 overflows int32 for large widths. */
    if (stride <= 0 || (uint64_t)(uint32_t)stride < (uint64_t)(uint32_t)width * 4u) {
        wl_resource_post_error(res, WL_SHM_ERROR_INVALID_STRIDE, "stride too small");
        return;
    }
    if (!shm_buffer_fits(pool->size, offset, stride, height)) {
        wl_resource_post_error(res, WL_SHM_ERROR_INVALID_FD, "buffer outside pool");
        return;
    }
    if (format != WL_SHM_FORMAT_ARGB8888 && format != WL_SHM_FORMAT_XRGB8888) {
        wl_resource_post_error(res, WL_SHM_ERROR_INVALID_FORMAT, "unsupported format");
        return;
    }
    struct wl_resource *bres = wl_resource_create(client, &wl_buffer_interface,
                                                 wl_resource_get_version(res), id);
    if (bres == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlBuffer *b = calloc(1, sizeof *b);
    if (b == NULL) {
        wl_resource_destroy(bres);
        wl_client_post_no_memory(client);
        return;
    }
    b->resource = bres;
    b->pool = pool;
    b->offset = offset;
    b->w = width;
    b->h = height;
    b->stride = stride;
    b->format = format;
    pool->refs++;
    wl_list_insert(&g_host.buffers, &b->link);
    wl_resource_set_implementation(bres, &buffer_impl, b, buffer_resource_destroy);
}

static void shm_pool_resize(struct wl_client *client, struct wl_resource *res, int32_t size) {
    (void)client;
    WmwlShmPool *pool = wl_resource_get_user_data(res);
    if (pool == NULL || size <= 0) return;
    if (ftruncate(pool->fd, (off_t)size) != 0) return;
    void *p = mremap(pool->data, pool->size, (size_t)size, MREMAP_MAYMOVE);
    if (p == MAP_FAILED) return;
    pool->data = p;
    pool->size = (size_t)size;
}

static const struct wl_shm_pool_interface shm_pool_impl = {
    .create_buffer = shm_pool_create_buffer,
    .destroy = shm_pool_destroy_req,
    .resize = shm_pool_resize,
};

static void shm_create_pool(struct wl_client *client, struct wl_resource *res, uint32_t id, int32_t fd, int32_t size) {
    NESTED_DEBUG("shm pool client=%p size=%d\n", (void *)client, (int)size);
    if (size <= 0) {
        close(fd);
        wl_resource_post_error(res, WL_SHM_ERROR_INVALID_FD, "invalid pool size");
        return;
    }
    /* Writable when the client's fd allows it (screencopy writes into client
     * buffers); fall back to read-only for O_RDONLY pools. */
    void *data = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) data = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
        close(fd);
        wl_resource_post_error(res, WL_SHM_ERROR_INVALID_FD, "mmap failed");
        return;
    }
    WmwlShmPool *pool = calloc(1, sizeof *pool);
    if (pool == NULL) {
        munmap(data, (size_t)size);
        close(fd);
        wl_client_post_no_memory(client);
        return;
    }
    pool->refs = 1;
    pool->data = data;
    pool->size = (size_t)size;
    pool->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    close(fd);
    struct wl_resource *pres = wl_resource_create(client, &wl_shm_pool_interface,
                                                 wl_resource_get_version(res), id);
    if (pres == NULL) {
        munmap(data, (size_t)size);
        if (pool->fd >= 0) close(pool->fd);
        free(pool);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(pres, &shm_pool_impl, pool, shm_pool_resource_destroy);
}

static const struct wl_shm_interface shm_impl = {
    .create_pool = shm_create_pool,
};

void shm_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wl_shm_interface, version, id);
    if (res == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &shm_impl, NULL, NULL);
    wl_shm_send_format(res, WL_SHM_FORMAT_ARGB8888);
    wl_shm_send_format(res, WL_SHM_FORMAT_XRGB8888);
}
/* Defined with the public capture API below. */
int capture_scene_rgba(WmwlHost *h, int32_t x, int32_t y, int32_t w, int32_t ht, uint8_t *out);


/* ------------------------------------------------------------------------- */
/* GLES2 renderer                                                             */
/* ------------------------------------------------------------------------- */

static const char *VS_SRC =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "uniform vec2 u_size;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  vec2 p = a_pos / u_size * 2.0 - 1.0;\n"
    "  gl_Position = vec4(p.x, -p.y, 0.0, 1.0);\n"
    "  v_uv = a_uv;\n"
    "}\n";

/* Draw modes (u_mode). Modes 1/2 sample BGRX-in-memory textures (wl_shm
 * ARGB8888/XRGB8888, bar pixels, single-pixel buffers) uploaded as GL_RGBA, so
 * the shader swaps red and blue back. Modes 3/4 sample EGLImage dmabuf
 * textures, which already return canonical RGBA: swapping them tints every
 * color (pure red rendered blue, light text reddish). Modes 2/4 ignore alpha
 * for opaque formats. */
static const char *FS_SRC =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "uniform sampler2D u_lut;\n"
    "uniform vec4 u_color;\n"
    "uniform int u_mode;\n"
    "uniform int u_gamma;\n"
    "void main() {\n"
    "  vec4 rgba;\n"
    "  if (u_mode == 0) { rgba = u_color; }\n"
    "  else {\n"
    "    vec4 c = texture2D(u_tex, v_uv);\n"
    "    rgba = c;\n"
    "    if (u_mode == 1 || u_mode == 2) rgba = vec4(c.b, c.g, c.r, c.a);\n"
    "    if (u_mode == 2 || u_mode == 4) rgba.a = 1.0;\n"
    "    rgba = rgba * u_color;\n"
    "  }\n"
    "  if (u_gamma == 1) {\n"
    "    vec3 c = clamp(rgba.rgb, 0.0, 1.0);\n"
    "    float u = c.r * 0.99609375 + 0.001953125;\n"
    "    float v = c.g * 0.99609375 + 0.001953125;\n"
    "    float w = c.b * 0.99609375 + 0.001953125;\n"
    "    vec3 g = vec3(texture2D(u_lut, vec2(u, 0.16666667)).r,\n"
    "                  texture2D(u_lut, vec2(v, 0.5)).g,\n"
    "                  texture2D(u_lut, vec2(w, 0.83333333)).b);\n"
    "    rgba.rgb = g;\n"
    "  }\n"
    "  gl_FragColor = rgba;\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(sh, sizeof log, NULL, log);
        fprintf(stderr, "instantwm: wayland shader compile failed: %s\n", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

int gl_init(WmwlHost *h) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, VS_SRC);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, FS_SRC);
    if (vs == 0 || fs == 0) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    h->program = glCreateProgram();
    glAttachShader(h->program, vs);
    glAttachShader(h->program, fs);
    glLinkProgram(h->program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(h->program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog(h->program, sizeof log, NULL, log);
        fprintf(stderr, "instantwm: wayland shader link failed: %s\n", log);
        glDeleteProgram(h->program);
        h->program = 0;
        return 0;
    }
    h->attr_pos = (GLuint)glGetAttribLocation(h->program, "a_pos");
    h->attr_uv = (GLuint)glGetAttribLocation(h->program, "a_uv");
    h->uni_size = glGetUniformLocation(h->program, "u_size");
    h->uni_color = glGetUniformLocation(h->program, "u_color");
    h->uni_tex = glGetUniformLocation(h->program, "u_tex");
    h->uni_mode = glGetUniformLocation(h->program, "u_mode");
    h->uni_lut = glGetUniformLocation(h->program, "u_lut");
    h->uni_gamma = glGetUniformLocation(h->program, "u_gamma");
    glGenBuffers(1, &h->vbo);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    h->gl_ready = 1;
    return 1;
}

/* Give the headless host a GL context for pixel-level tests: a surfaceless
 * EGL display (Mesa) with a 1x1 pbuffer, so render_scene can be pointed at an
 * offscreen framebuffer. Returns 0 when EGL/GLES2 is unavailable - the test
 * then skips, it never fails the suite on machines without a GL driver. */
static int gl_init_headless(WmwlHost *h) {
    if (h->gl_ready) return 1;
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = EGL_NO_DISPLAY;
    if (get_platform != NULL) {
        dpy = get_platform(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    }
    if (dpy == EGL_NO_DISPLAY) dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY) return 0;
    EGLint major = 0, minor = 0;
    if (!eglInitialize(dpy, &major, &minor)) return 0;
    if (!eglBindAPI(EGL_OPENGL_ES_API)) { eglTerminate(dpy); return 0; }
    EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLConfig cfg;
    EGLint ncfg = 0;
    if (!eglChooseConfig(dpy, cfg_attr, &cfg, 1, &ncfg) || ncfg < 1) { eglTerminate(dpy); return 0; }
    EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    if (ctx == EGL_NO_CONTEXT) { eglTerminate(dpy); return 0; }
    EGLint pb_attr[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    EGLSurface pb = eglCreatePbufferSurface(dpy, cfg, pb_attr);
    if (pb == EGL_NO_SURFACE) { eglDestroyContext(dpy, ctx); eglTerminate(dpy); return 0; }
    if (!eglMakeCurrent(dpy, pb, pb, ctx)) {
        eglDestroySurface(dpy, pb);
        eglDestroyContext(dpy, ctx);
        eglTerminate(dpy);
        return 0;
    }
    /* Stored in the same fields as the nested host so wmwl_close /
     * host_disconnect release them unchanged. */
    h->egl_display = dpy;
    h->egl_context = ctx;
    h->egl_surface = pb;
    h->egl_config = cfg;
    return gl_init(h);
}

/* Ensure a GL context exists: the nested host already has one; a headless
 * host creates its surfaceless context on demand (format probing, capture).
 * Returns 0 when GL is unavailable. */
int gl_ensure(WmwlHost *h) {
    if (h == NULL) return 0;
    if (h->gl_ready) return 1;
    if (h->host_display != NULL) return 0;
    return gl_init_headless(h);
}

/* ------------------------------------------------------------------------- */
/* Output / mirror projection                                                 */
/* ------------------------------------------------------------------------- */

/* One active projection while drawing the scene. Inactive means raw
 * framebuffer coordinates (foreign-toplevel capture, dmabuf blit and the DRM
 * scene loop rely on that unchanged). For the nested/headless output the
 * logical WM scene is mapped into the raw output framebuffer
 * (h->width x h->height) through the output transform and integer scale:
 *   logical (lx, ly)
 *     -> (lx - output_x, ly - output_y) * scale
 *     -> vT(wl_output_transform.invert, transformed mode area) -> raw px.
 * Mirror projections map a source logical content rectangle through
 * MirrorProjection::fit's uniform scale and centered offset instead. */
typedef struct RenderProjection {
    int active;
    int mirror;
    int32_t mode_w, mode_h;      /* target framebuffer dimensions (raw px) */
    int32_t origin_x, origin_y;  /* output logical position */
    int32_t transform;           /* wl_output_transform 0..7 */
    double scale;                /* output scale (>= 1) */
    /* mirror projection (Rust MirrorProjection) */
    double mirror_scale;
    double mirror_off_x, mirror_off_y;
    double mirror_src_x, mirror_src_y;
    double mirror_src_w, mirror_src_h;
    /* Raw-pixel clip applied to every scene draw (output: whole target;
     * mirror: mapped source content clamped to the target, cropping overhang
     * and keeping contain bars clear). */
    int base_clip;
    int32_t base_clip_x, base_clip_y, base_clip_w, base_clip_h;
} RenderProjection;

static RenderProjection g_proj;

/* Nested has one head. DRM stores this state per scanout. */
static WmwlMirror g_output_mirror;

void wmwl_output_mirror_reset(void) {
    memset(&g_output_mirror, 0, sizeof g_output_mirror);
}

int32_t wmwl_set_output_mirror(uint64_t handle, int32_t enabled,
                               int32_t content_w, int32_t content_h,
                               int32_t fit) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    if (!enabled || content_w <= 0 || content_h <= 0
        || content_w > WM_MAX_OUTPUT_DIM || content_h > WM_MAX_OUTPUT_DIM) {
        g_output_mirror.enabled = 0;
        mark_dirty(h);
        return 1;
    }
    g_output_mirror.enabled = 1;
    g_output_mirror.content_w = content_w;
    g_output_mirror.content_h = content_h;
    g_output_mirror.fit = fit != 0 ? 1 : 0;
    mark_dirty(h);
    return 1;
}

static void projection_clear(void) { memset(&g_proj, 0, sizeof g_proj); }

static void projection_set_output(int width, int height, int x, int y, int transform, double scale, WmwlMirror mirror) {
    projection_clear();
    g_proj.active = 1;
    g_proj.mode_w = width;
    g_proj.mode_h = height;
    g_proj.origin_x = x;
    g_proj.origin_y = y;
    g_proj.transform = transform >= 0 && transform <= 7 ? transform : 0;
    g_proj.scale = scale;
    g_proj.base_clip = 1;
    g_proj.base_clip_x = 0;
    g_proj.base_clip_y = 0;
    g_proj.base_clip_w = g_proj.mode_w;
    g_proj.base_clip_h = g_proj.mode_h;
    if (mirror.enabled) {
        /* Target is the mirror head's transformed physical mode area; the
         * output transform is applied to the fitted content afterwards. */
        int swaps = wmwl_transform_swaps(g_proj.transform);
        double tw = (double)(swaps ? g_proj.mode_h : g_proj.mode_w);
        double th = (double)(swaps ? g_proj.mode_w : g_proj.mode_h);
        double cw = (double)mirror.content_w;
        double ch = (double)mirror.content_h;
        double rw = tw / cw, rh = th / ch;
        double fit_scale = mirror.fit == 1
            ? (rw > rh ? rw : rh) : (rw < rh ? rw : rh);
        int32_t scaled_w = (int32_t)round(cw * fit_scale);
        int32_t scaled_h = (int32_t)round(ch * fit_scale);
        g_proj.mirror = 1;
        g_proj.mirror_scale = fit_scale;
        g_proj.mirror_off_x = (double)(((int32_t)tw - scaled_w) / 2);
        g_proj.mirror_off_y = (double)(((int32_t)th - scaled_h) / 2);
        g_proj.mirror_src_x = x;
        g_proj.mirror_src_y = y;
        g_proj.mirror_src_w = cw;
        g_proj.mirror_src_h = ch;
    }
}

/* Forward logical scene point -> raw framebuffer pixel. */
static void projection_forward(double lx, double ly, double *rx, double *ry) {
    int swaps = wmwl_transform_swaps(g_proj.transform);
    double aw = (double)(swaps ? g_proj.mode_h : g_proj.mode_w);
    double ah = (double)(swaps ? g_proj.mode_w : g_proj.mode_h);
    double ux, uy;
    if (g_proj.mirror) {
        ux = (lx - g_proj.mirror_src_x) * g_proj.mirror_scale + g_proj.mirror_off_x;
        uy = (ly - g_proj.mirror_src_y) * g_proj.mirror_scale + g_proj.mirror_off_y;
    } else {
        ux = (lx - (double)g_proj.origin_x) * g_proj.scale;
        uy = (ly - (double)g_proj.origin_y) * g_proj.scale;
    }
    double ox = ux, oy = uy;
    wmwl_transform_point(wmwl_transform_invert(g_proj.transform), aw, ah, ux, uy, &ox, &oy);
    if (rx) *rx = ox;
    if (ry) *ry = oy;
}

/* Inverse raw framebuffer pixel -> logical scene point. */
static void projection_inverse(double rx, double ry, double *lx, double *ly) {
    double ux = rx, uy = ry;
    wmwl_transform_point(g_proj.transform, (double)g_proj.mode_w, (double)g_proj.mode_h,
                         rx, ry, &ux, &uy);
    if (g_proj.mirror) {
        if (lx) *lx = (ux - g_proj.mirror_off_x) / g_proj.mirror_scale + g_proj.mirror_src_x;
        if (ly) *ly = (uy - g_proj.mirror_off_y) / g_proj.mirror_scale + g_proj.mirror_src_y;
        return;
    }
    if (lx) *lx = ux / g_proj.scale + (double)g_proj.origin_x;
    if (ly) *ly = uy / g_proj.scale + (double)g_proj.origin_y;
}

typedef struct RawRect { double x0, y0, x1, y1; } RawRect;

static RawRect projection_map_rect(double x, double y, double w, double ht) {
    double xs[4] = { x, x + w, x, x + w };
    double ys[4] = { y, y, y + ht, y + ht };
    double minx = 0.0, miny = 0.0, maxx = 0.0, maxy = 0.0;
    for (int i = 0; i < 4; i++) {
        double rx = 0.0, ry = 0.0;
        projection_forward(xs[i], ys[i], &rx, &ry);
        if (i == 0 || rx < minx) minx = rx;
        if (i == 0 || ry < miny) miny = ry;
        if (i == 0 || rx > maxx) maxx = rx;
        if (i == 0 || ry > maxy) maxy = ry;
    }
    RawRect r = { minx, miny, maxx, maxy };
    return r;
}

static int32_t raw_floor(double v) {
    double d = floor(v + 1e-6);
    if (d < 0.0) return 0;
    if (d > 1.0e9) return 1000000000;
    return (int32_t)d;
}

static int32_t raw_ceil(double v) {
    double d = ceil(v - 1e-6);
    if (d < 0.0) return 0;
    if (d > 1.0e9) return 1000000000;
    return (int32_t)d;
}

/* Map a logical clip rectangle to integer raw scissor coordinates and
 * intersect it with the projection's base clip / target bounds. */
static int projection_clip_rect(int has_scissor, double sx, double sy, double sw, double sh,
                                int32_t *cx, int32_t *cy, int32_t *cw, int32_t *ch) {
    int32_t x0 = 0, y0 = 0, x1 = g_proj.mode_w, y1 = g_proj.mode_h;
    if (g_proj.base_clip) {
        x0 = g_proj.base_clip_x;
        y0 = g_proj.base_clip_y;
        x1 = g_proj.base_clip_x + g_proj.base_clip_w;
        y1 = g_proj.base_clip_y + g_proj.base_clip_h;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > g_proj.mode_w) x1 = g_proj.mode_w;
        if (y1 > g_proj.mode_h) y1 = g_proj.mode_h;
    }
    if (has_scissor) {
        RawRect r = projection_map_rect(sx, sy, sw, sh);
        int32_t rx0 = raw_floor(r.x0);
        int32_t ry0 = raw_floor(r.y0);
        int32_t rx1 = raw_ceil(r.x1);
        int32_t ry1 = raw_ceil(r.y1);
        if (rx0 > x0) x0 = rx0;
        if (ry0 > y0) y0 = ry0;
        if (rx1 < x1) x1 = rx1;
        if (ry1 < y1) y1 = ry1;
    }
    if (x1 <= x0 || y1 <= y0) return 0;
    *cx = x0;
    *cy = y0;
    *cw = x1 - x0;
    *ch = y1 - y0;
    return 1;
}

static void raw_quad_uv_corners(WmwlHost *h,
                                double x0, double y0, double x1, double y1,
                                GLuint tex, int mode,
                                float r, float g, float b, float a,
                                float utl, float vtl, float utr, float vtr,
                                float ubr, float vbr, float ubl, float vbl,
                                int scissor, int32_t scx, int32_t scy, int32_t scw, int32_t sch) {
    if (!h->gl_ready) return;
    if (scissor && (scw <= 0 || sch <= 0)) return;
    float vp_w = (float)(g_proj.active ? g_proj.mode_w : h->width);
    float vp_h = (float)(g_proj.active ? g_proj.mode_h : h->height);
    GLfloat verts[24] = {
        (GLfloat)x0, (GLfloat)y0, utl, vtl,
        (GLfloat)x1, (GLfloat)y0, utr, vtr,
        (GLfloat)x1, (GLfloat)y1, ubr, vbr,
        (GLfloat)x0, (GLfloat)y0, utl, vtl,
        (GLfloat)x1, (GLfloat)y1, ubr, vbr,
        (GLfloat)x0, (GLfloat)y1, ubl, vbl,
    };
    glUseProgram(h->program);
    glUniform2f(h->uni_size, vp_w, vp_h);
    glUniform4f(h->uni_color, r, g, b, a);
    glUniform1i(h->uni_mode, mode);
    glUniform1i(h->uni_tex, 0);
    int gamma_on = h->gamma_draw_enabled && h->gamma_lut_ready;
    glUniform1i(h->uni_gamma, gamma_on ? 1 : 0);
    if (gamma_on) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, h->gamma_lut_tex);
        glUniform1i(h->uni_lut, 1);
    }
    if (mode != 0) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
    }
    if (scissor) {
        glEnable(GL_SCISSOR_TEST);
        glScissor(scx, (GLint)vp_h - (scy + sch), scw, sch);
    }
    glBindBuffer(GL_ARRAY_BUFFER, h->vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof verts, verts, GL_STREAM_DRAW);
    glEnableVertexAttribArray(h->attr_pos);
    glVertexAttribPointer(h->attr_pos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), (void *)0);
    glEnableVertexAttribArray(h->attr_uv);
    glVertexAttribPointer(h->attr_uv, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), (void *)(2 * sizeof(GLfloat)));
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glDisableVertexAttribArray(h->attr_pos);
    glDisableVertexAttribArray(h->attr_uv);
    if (scissor) glDisable(GL_SCISSOR_TEST);
}

/* Draw one logical quad with explicit per-corner texture coordinates
 * (TL, TR, BR, BL) through the active projection. */
static void scene_quad_uv_corners(WmwlHost *h,
                                  double x, double y, double w, double ht,
                                  GLuint tex, int mode,
                                  float r, float g, float b, float a,
                                  float utl, float vtl, float utr, float vtr,
                                  float ubr, float vbr, float ubl, float vbl,
                                  int scissor, double sx, double sy, double sw, double sh) {
    if (!g_proj.active) {
        raw_quad_uv_corners(h, x, y, x + w, y + ht, tex, mode, r, g, b, a,
                            utl, vtl, utr, vtr, ubr, vbr, ubl, vbl,
                            scissor, (int32_t)sx, (int32_t)sy, (int32_t)sw, (int32_t)sh);
        return;
    }
    if (w == 0.0 || ht == 0.0) return;
    RawRect rr = projection_map_rect(x, y, w, ht);
    if (rr.x1 <= rr.x0 || rr.y1 <= rr.y0) return;
    int32_t cx = 0, cy = 0, cw = 0, ch = 0;
    if (!projection_clip_rect(scissor, sx, sy, sw, sh, &cx, &cy, &cw, &ch)) return;
    /* Map raw corners back to logical UVs so rotation/flip transforms carry
     * the texture content with the scene. */
    double rxs[4] = { rr.x0, rr.x1, rr.x1, rr.x0 };
    double rys[4] = { rr.y0, rr.y0, rr.y1, rr.y1 };
    double uvs[4][2];
    for (int i = 0; i < 4; i++) {
        double llx = x, lly = y;
        projection_inverse(rxs[i], rys[i], &llx, &lly);
        double nx = (llx - x) / w;
        double ny = (lly - y) / ht;
        double u = (1.0 - nx) * (1.0 - ny) * (double)utl
                 + nx * (1.0 - ny) * (double)utr
                 + (1.0 - nx) * ny * (double)ubl
                 + nx * ny * (double)ubr;
        double v = (1.0 - nx) * (1.0 - ny) * (double)vtl
                 + nx * (1.0 - ny) * (double)vtr
                 + (1.0 - nx) * ny * (double)vbl
                 + nx * ny * (double)vbr;
        uvs[i][0] = u;
        uvs[i][1] = v;
    }
    raw_quad_uv_corners(h, rr.x0, rr.y0, rr.x1, rr.y1, tex, mode, r, g, b, a,
                        (float)uvs[0][0], (float)uvs[0][1],
                        (float)uvs[1][0], (float)uvs[1][1],
                        (float)uvs[2][0], (float)uvs[2][1],
                        (float)uvs[3][0], (float)uvs[3][1],
                        1, cx, cy, cw, ch);
}

void draw_quad_uv(WmwlHost *h, float x, float y, float w, float ht,
                  GLuint tex, int mode, float r, float g, float b, float a,
                  float u0, float v0, float u1, float v1,
                  int scissor, int scx, int scy, int scw, int sch) {
    if (!h->gl_ready) return;
    if (scissor && (scw <= 0 || sch <= 0)) return;
    if (!g_proj.active) {
        raw_quad_uv_corners(h, (double)x, (double)y, (double)x + (double)w, (double)y + (double)ht,
                            tex, mode, r, g, b, a,
                            u0, v0, u1, v0, u1, v1, u0, v1,
                            scissor, scx, scy, scw, sch);
        return;
    }
    scene_quad_uv_corners(h, (double)x, (double)y, (double)w, (double)ht, tex, mode,
                          r, g, b, a, u0, v0, u1, v0, u1, v1, u0, v1,
                          scissor, (double)scx, (double)scy, (double)scw, (double)sch);
}

void draw_quad(WmwlHost *h, float x, float y, float w, float ht,
               GLuint tex, int mode, float r, float g, float b, float a,
               int scissor, int scx, int scy, int scw, int sch) {
    draw_quad_uv(h, x, y, w, ht, tex, mode, r, g, b, a, 0.0f, 0.0f, 1.0f, 1.0f,
                 scissor, scx, scy, scw, sch);
}

static void draw_raw_solid(WmwlHost *h, int32_t x, int32_t y, int32_t w, int32_t ht, uint32_t argb) {
    float a = (float)((argb >> 24) & 0xFFu) / 255.0f;
    float r = (float)((argb >> 16) & 0xFFu) / 255.0f;
    float g = (float)((argb >> 8) & 0xFFu) / 255.0f;
    float b = (float)(argb & 0xFFu) / 255.0f;
    raw_quad_uv_corners(h, (double)x, (double)y, (double)x + (double)w, (double)y + (double)ht,
                        0, 0, r, g, b, a,
                        0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f,
                        0, 0, 0, 0, 0);
}

static void draw_solid(WmwlHost *h, int32_t x, int32_t y, int32_t w, int32_t ht, uint32_t argb) {
    float a = (float)((argb >> 24) & 0xFFu) / 255.0f;
    float r = (float)((argb >> 16) & 0xFFu) / 255.0f;
    float g = (float)((argb >> 8) & 0xFFu) / 255.0f;
    float b = (float)(argb & 0xFFu) / 255.0f;
    draw_quad(h, (float)x, (float)y, (float)w, (float)ht, 0, 0, r, g, b, a, 0, 0, 0, 0, 0);
}

static GLuint buffer_texture(WmwlBuffer *b) {
    if (b->kind == WM_BUF_DMABUF) return dmabuf_texture(b);
    if (b->kind == WM_BUF_SOLID) {
        /* wp_single_pixel_buffer_v1: a 1x1 texture of the requested colour,
         * stretched to the surface by the caller. The shader swaps red and
         * blue (shm ARGB is BGRA in memory), so store B,G,R,A. */
        if (b->tex_valid) return b->tex;
        if (b->tex == 0) glGenTextures(1, &b->tex);
        glBindTexture(GL_TEXTURE_2D, b->tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        uint8_t px[4] = {
            (uint8_t)(b->solid_argb & 0xFFu),
            (uint8_t)((b->solid_argb >> 8) & 0xFFu),
            (uint8_t)((b->solid_argb >> 16) & 0xFFu),
            (uint8_t)((b->solid_argb >> 24) & 0xFFu),
        };
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        b->tex_valid = 1;
        return b->tex;
    }
    if (b->pool == NULL || b->pool->data == NULL) return 0;
    if (b->tex_valid) return b->tex;
    if (b->w <= 0 || b->h <= 0 || b->w > WM_MAX_BUFFER_DIM || b->h > WM_MAX_BUFFER_DIM
        || (int64_t)b->w * (int64_t)b->h > WM_MAX_BUFFER_PIXELS) return 0;
    /* The pool can be resized (even shrunk) after the buffer was created:
     * re-check the range before reading through the offset. */
    if (!shm_buffer_fits(b->pool->size, b->offset, b->stride, b->h)) return 0;
    if (b->tex == 0) glGenTextures(1, &b->tex);
    glBindTexture(GL_TEXTURE_2D, b->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    /* The client's pixels start at the buffer's pool offset, not the pool
     * base (foot keeps its content buffer at 128 MiB into a 512 MiB pool). */
    const uint8_t *base = (const uint8_t *)b->pool->data + b->offset;
    if ((size_t)b->stride == (size_t)b->w * 4u) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, b->w, b->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, base);
    } else {
        uint8_t *packed = malloc((size_t)b->w * (size_t)b->h * 4u);
        if (packed == NULL) return 0;
        for (int32_t row = 0; row < b->h; row++) {
            memcpy(packed + (size_t)row * (size_t)b->w * 4u,
                   base + (size_t)row * (size_t)b->stride,
                   (size_t)b->w * 4u);
        }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, b->w, b->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, packed);
        free(packed);
    }
    b->tex_valid = 1;
    return b->tex;
}

/* Texture draw mode for a buffer. shm pools, bar pixels and single-pixel
 * buffers hold BGRX (0xAARRGGBB words / ARGB8888 little-endian memory)
 * uploaded as GL_RGBA, so the shader must swap red and blue. A dmabuf is
 * sampled through an EGLImage that already resolves its DRM fourcc to RGBA:
 * swapping it would tint every client. The table itself lives in Blood
 * (wl_buffer_draw_mode in wayland.blood); the host reports the buffer's raw
 * (kind, format, solid) triple through the installed hook. */
int buffer_draw_mode(WmwlBuffer *b) {
    if (b == NULL) return WM_DRAW_SWAP;
    if (g_wmwl_buffer_mode != NULL) {
        return (int)g_wmwl_buffer_mode((uint32_t)b->kind, b->format, b->solid_argb);
    }
    /* Not installed yet (a host opened outside the backend): mirror the Blood
     * table for the common shm/solid/dmabuf formats, including the opaque
     * XRGB alpha override. */
    if (b->kind == WM_BUF_DMABUF) {
        int opaque = b->format == DRM_FORMAT_XRGB8888 || b->format == DRM_FORMAT_XBGR8888
            || b->format == DRM_FORMAT_RGBX8888 || b->format == DRM_FORMAT_BGRX8888;
        return opaque ? WM_DRAW_RGBA_OPAQUE : WM_DRAW_RGBA;
    }
    int opaque = b->kind == WM_BUF_SOLID ? ((b->solid_argb >> 24) == 0xFFu)
                                         : (b->format == WL_SHM_FORMAT_XRGB8888);
    return opaque ? WM_DRAW_SWAP_OPAQUE : WM_DRAW_SWAP;
}

/* Logical size of a surface's buffer content after wl_surface.buffer_scale
 * and wl_surface.buffer_transform: 90/270 and flipped 90/270 swap the buffer
 * dimensions before dividing by scale. */
static int buffer_transform_swaps(int32_t transform) {
    return transform == 1 || transform == 3 || transform == 5 || transform == 7;
}

static void surface_content_size(WmwlSurface *s, int32_t *ow, int32_t *oh) {
    int32_t bw = s->bw > 0 ? s->bw : 0;
    int32_t bh = s->bh > 0 ? s->bh : 0;
    int swaps = buffer_transform_swaps(s->buffer_transform);
    int32_t tw = swaps ? bh : bw;
    int32_t th = swaps ? bw : bh;
    int32_t sc = surface_scale(s);
    if (sc < 1) sc = 1;
    int32_t w = tw / sc;
    int32_t ht = th / sc;
    if (w < 1) w = 1;
    if (ht < 1) ht = 1;
    *ow = w;
    *oh = ht;
}

/* Map a normalized surface-content corner (nx, ny) to buffer texture UV,
 * applying wp_viewporter source crop and wl_surface.buffer_transform. */
static void surface_uv_at(WmwlSurface *s, double nx, double ny, double *u, double *v) {
    int32_t bw = s->bw > 0 ? s->bw : (s->buffer != NULL ? s->buffer->w : 1);
    int32_t bh = s->bh > 0 ? s->bh : (s->buffer != NULL ? s->buffer->h : 1);
    int32_t sc = surface_scale(s);
    if (sc < 1) sc = 1;
    int32_t Tb = s->buffer_transform >= 0 && s->buffer_transform <= 7
        ? s->buffer_transform : 0;
    int swaps = buffer_transform_swaps(Tb);
    double tw = (double)(swaps ? bh : bw);
    double th = (double)(swaps ? bw : bh);
    if (bw <= 0 || bh <= 0 || tw <= 0.0 || th <= 0.0) {
        *u = nx;
        *v = ny;
        return;
    }
    double sx_px, sy_px;
    if (s->vp_src_set) {
        sx_px = (s->vp_src_x + nx * s->vp_src_w) * (double)sc;
        sy_px = (s->vp_src_y + ny * s->vp_src_h) * (double)sc;
    } else {
        sx_px = nx * tw;
        sy_px = ny * th;
    }
    /* Buffer transform maps buffer pixels -> surface content pixels; invert
     * to sample the buffer from a surface point. */
    double bx = 0.0, by = 0.0;
    wmwl_transform_point(wmwl_transform_invert(Tb), tw, th, sx_px, sy_px, &bx, &by);
    *u = bx / (double)bw;
    *v = by / (double)bh;
}

/// Draw one surface buffer with its local origin at `(ox, oy)` in output
/// coordinates, clipped to `(clip_x, clip_y, clip_w, clip_h)` when `has_clip`.
/* Rendered logical size of a surface's content (buffer transform/scale,
 * single-pixel override, viewporter destination). Mirrors the quad size in
 * draw_surface_quad_at; hit testing uses the same extent. */
void surface_render_size(WmwlSurface *s, int32_t *ow, int32_t *oh) {
    int32_t w = 1, ht = 1;
    surface_content_size(s, &w, &ht);
    if (s->buffer != NULL && s->buffer->kind == WM_BUF_SOLID && s->sw > 0) {
        w = s->sw;
        ht = s->sh > 0 ? s->sh : s->sw;
    }
    if (s->vp_dst_set) {
        w = s->vp_dst_w > 0 ? s->vp_dst_w : 1;
        ht = s->vp_dst_h > 0 ? s->vp_dst_h : 1;
    }
    if (w < 1) w = 1;
    if (ht < 1) ht = 1;
    if (ow != NULL) *ow = w;
    if (oh != NULL) *oh = ht;
}

static void draw_surface_quad_at(WmwlHost *h, WmwlSurface *s, int32_t ox, int32_t oy,
                                 int32_t clip_x, int32_t clip_y, int32_t clip_w, int32_t clip_h,
                                 int has_clip) {
    if (s->buffer == NULL) return;
    GLuint tex = buffer_texture(s->buffer);
    if (tex == 0) return;
    int32_t w = 1, ht = 1;
    surface_render_size(s, &w, &ht);
    int mode = buffer_draw_mode(s->buffer);
    float alpha = (float)s->alpha_modifier / 65536.0f;
    double utl = 0.0, vtl = 0.0, utr = 1.0, vtr = 0.0;
    double ubr = 1.0, vbr = 1.0, ubl = 0.0, vbl = 1.0;
    surface_uv_at(s, 0.0, 0.0, &utl, &vtl);
    surface_uv_at(s, 1.0, 0.0, &utr, &vtr);
    surface_uv_at(s, 1.0, 1.0, &ubr, &vbr);
    surface_uv_at(s, 0.0, 1.0, &ubl, &vbl);
    int32_t scx = clip_x, scy = clip_y, cw = clip_w, ch = clip_h;
    if (!has_clip) { scx = ox; scy = oy; cw = w; ch = ht; }
    scene_quad_uv_corners(h, (double)ox, (double)oy, (double)w, (double)ht,
                          tex, mode, 1.0f, 1.0f, 1.0f, alpha,
                          (float)utl, (float)vtl, (float)utr, (float)vtr,
                          (float)ubr, (float)vbr, (float)ubl, (float)vbl,
                          1, (double)scx, (double)scy, (double)cw, (double)ch);
}

/// Draw a standalone surface whose WM rect starts at `(x, y)`:
/// window geometry offsets the buffer origin so the client's window geometry
/// top-left lands on the WM rect, and the WM rect clips its content.
static void draw_surface_quad(WmwlHost *h, WmwlSurface *s, int32_t x, int32_t y) {
    int32_t cw = 1, ch = 1;
    surface_content_size(s, &cw, &ch);
    if (s->sw > 0) cw = s->sw;
    if (s->sh > 0) ch = s->sh;
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;
    draw_surface_quad_at(h, s, x - surface_geo_x(s), y - surface_geo_y(s),
                         x, y, cw, ch, 1);
}

/* Draw one surface stack (children below the parent, the surface itself,
 * then children above it, recursively). Subsurface stacking order is rebuilt
 * from place_above/place_below in wayland_surface.c; sub_parent_below is the
 * number of committed children below the parent in parent->subsurfaces.
 * Foot's CSD titlebar is a child at (0, -26) with nested button subsurfaces;
 * the parent's geometry offset anchors the buffer origin and the root WM
 * rect clips the whole tree. */
static void draw_surface_stack_at(WmwlHost *h, WmwlSurface *s,
                                  int32_t ox, int32_t oy,
                                  int32_t clip_x, int32_t clip_y,
                                  int32_t clip_w, int32_t clip_h) {
    if (s->buffer == NULL) return;
    int count = 0;
    WmwlSurface *child;
    wl_list_for_each(child, &s->subsurfaces, link_sub) count++;
    int below = s->sub_parent_below;
    if (below < 0) below = 0;
    if (below > count) below = count;
    int idx = 0;
    wl_list_for_each(child, &s->subsurfaces, link_sub) {
        if (idx >= below) break;
        draw_surface_stack_at(h, child, ox + child->sub_x, oy + child->sub_y,
                              clip_x, clip_y, clip_w, clip_h);
        idx++;
    }
    draw_surface_quad_at(h, s, ox, oy, clip_x, clip_y, clip_w, clip_h, 1);
    idx = 0;
    wl_list_for_each(child, &s->subsurfaces, link_sub) {
        if (idx++ < below) continue;
        draw_surface_stack_at(h, child, ox + child->sub_x, oy + child->sub_y,
                              clip_x, clip_y, clip_w, clip_h);
    }
}

void draw_surface_tree(WmwlHost *h, WmwlSurface *s) {
    /* Explicit sync: never sample the buffer before its acquire point is
     * signalled; the syncobj fd wakes the loop and the frame retries. */
    if (!sync_surface_ready(s)) {
        h->sync_blocked = 1;
        return;
    }
    if (s->wm_mapped || s->layer_mapped || s->role == WM_ROLE_POPUP) {
        int32_t content_w = 1, content_h = 1;
        surface_content_size(s, &content_w, &content_h);
        if (s->border_w > 0 && s->wm_mapped) {
            int32_t bw = s->border_w;
            int32_t outer_w = (s->sw > 0 ? s->sw : content_w) + 2 * bw;
            int32_t outer_h = (s->sh > 0 ? s->sh : content_h) + 2 * bw;
            int32_t outer_x = s->sx - bw;
            int32_t outer_y = s->sy - bw;
            /* Paint a ring, not a filled rect behind the client: transparent
             * surfaces must reveal the background, not the border accent. */
            if (outer_w > 0 && outer_h > 0) {
                draw_solid(h, outer_x, outer_y, outer_w, bw, s->border_argb);
                draw_solid(h, outer_x, outer_y + outer_h - bw, outer_w, bw, s->border_argb);
                int32_t mid_h = outer_h - 2 * bw;
                if (mid_h > 0) {
                    draw_solid(h, outer_x, outer_y + bw, bw, mid_h, s->border_argb);
                    draw_solid(h, outer_x + outer_w - bw, outer_y + bw, bw, mid_h, s->border_argb);
                }
            }
        }
        int32_t ox = s->sx - surface_geo_x(s);
        int32_t oy = s->sy - surface_geo_y(s);
        int32_t cw = s->sw > 0 ? s->sw : content_w;
        int32_t ch = s->sh > 0 ? s->sh : content_h;
        if (s->buffer == NULL) return;
        surface_sync_origins(h);
        int count = 0;
        WmwlSurface *child;
        wl_list_for_each(child, &s->subsurfaces, link_sub) count++;
        int below = s->sub_parent_below;
        if (below < 0) below = 0;
        if (below > count) below = count;
        int idx = 0;
        wl_list_for_each(child, &s->subsurfaces, link_sub) {
            if (idx >= below) break;
            draw_surface_stack_at(h, child, ox + child->sub_x, oy + child->sub_y,
                                  s->sx, s->sy, cw, ch);
            idx++;
        }
        draw_surface_quad_at(h, s, ox, oy, s->sx, s->sy, cw, ch, 1);
        idx = 0;
        wl_list_for_each(child, &s->subsurfaces, link_sub) {
            if (idx++ < below) continue;
            draw_surface_stack_at(h, child, ox + child->sub_x, oy + child->sub_y,
                                  s->sx, s->sy, cw, ch);
        }
    }
}

/* Cursor surface UV mapping for an explicit committed buffer (the surface's
 * bw/bh may already hold an uncommitted attach). Mirrors surface_uv_at with
 * buffer_transform + viewporter source. */
static void cursor_uv_at(WmwlSurface *s, WmwlBuffer *b, double nx, double ny,
                         double *u, double *v) {
    int32_t bw = b != NULL ? b->w : 0;
    int32_t bh = b != NULL ? b->h : 0;
    if (bw <= 0 || bh <= 0) {
        *u = nx;
        *v = ny;
        return;
    }
    int32_t sc = surface_scale(s);
    if (sc < 1) sc = 1;
    int32_t Tb = s->buffer_transform >= 0 && s->buffer_transform <= 7
        ? s->buffer_transform : 0;
    int swaps = buffer_transform_swaps(Tb);
    double tw = (double)(swaps ? bh : bw);
    double th = (double)(swaps ? bw : bh);
    double sx_px, sy_px;
    if (s->vp_src_set) {
        sx_px = (s->vp_src_x + nx * s->vp_src_w) * (double)sc;
        sy_px = (s->vp_src_y + ny * s->vp_src_h) * (double)sc;
    } else {
        sx_px = nx * tw;
        sy_px = ny * th;
    }
    double bx = 0.0, by = 0.0;
    wmwl_transform_point(wmwl_transform_invert(Tb), tw, th, sx_px, sy_px, &bx, &by);
    *u = bx / (double)bw;
    *v = by / (double)bh;
}

/* Draw one cursor-surface node's own content (the committed buffer, not a
 * pending attach) at logical origin (ox, oy). */
static void draw_cursor_quad_at(WmwlHost *h, WmwlSurface *s, double ox, double oy) {
    WmwlBuffer *b = cursor_surface_committed_buffer(s);
    if (b == NULL) return;
    GLuint tex = buffer_texture(b);
    if (tex == 0) return;
    int32_t w = 1, ht = 1;
    cursor_surface_logical_size(s, b, &w, &ht);
    double utl = 0.0, vtl = 0.0, utr = 1.0, vtr = 0.0;
    double ubr = 1.0, vbr = 1.0, ubl = 0.0, vbl = 1.0;
    cursor_uv_at(s, b, 0.0, 0.0, &utl, &vtl);
    cursor_uv_at(s, b, 1.0, 0.0, &utr, &vtr);
    cursor_uv_at(s, b, 1.0, 1.0, &ubr, &vbr);
    cursor_uv_at(s, b, 0.0, 1.0, &ubl, &vbl);
    float alpha = (float)s->alpha_modifier / 65536.0f;
    int mode = buffer_draw_mode(b);
    scene_quad_uv_corners(h, ox, oy, (double)w, (double)ht, tex, mode,
                          1.0f, 1.0f, 1.0f, alpha,
                          (float)utl, (float)vtl, (float)utr, (float)vtr,
                          (float)ubr, (float)vbr, (float)ubl, (float)vbl,
                          0, 0.0, 0.0, 0.0, 0.0);
}

/* Composite a cursor surface and its subsurface tree at `(ox, oy)` (the main
 * surface origin). Subsurface offsets are parent-relative and children follow
 * the same below-parent/above-parent stacking order as scene surfaces. */
static void draw_cursor_surface_tree(WmwlHost *h, WmwlSurface *s,
                                     double ox, double oy) {
    if (s == NULL || cursor_surface_committed_buffer(s) == NULL) return;
    int count = 0;
    WmwlSurface *child;
    wl_list_for_each(child, &s->subsurfaces, link_sub) count++;
    int below = s->sub_parent_below;
    if (below < 0) below = 0;
    if (below > count) below = count;
    int idx = 0;
    wl_list_for_each(child, &s->subsurfaces, link_sub) {
        if (idx >= below) break;
        draw_cursor_surface_tree(h, child, ox + (double)child->sub_x,
                                 oy + (double)child->sub_y);
        idx++;
    }
    draw_cursor_quad_at(h, s, ox, oy);
    idx = 0;
    wl_list_for_each(child, &s->subsurfaces, link_sub) {
        if (idx++ < below) continue;
        draw_cursor_surface_tree(h, child, ox + (double)child->sub_x,
                                 oy + (double)child->sub_y);
    }
}

/* Draw the effective client cursor surface (wl_pointer.set_cursor) over the
 * scene, with its hotspot at the pointer. Hidden/unfocused client cursors and
 * NULL-buffer cursor surfaces draw nothing; the parent compositor/theme cursor
 * handles the fallback in nested mode. wl_shm ARGB cursors are premultiplied
 * so the cursor pass blends with ONE, ONE_MINUS_SRC_ALPHA. */
static void draw_client_cursor(WmwlHost *h) {
    if (h == NULL || client_cursor_presentation(h) != 1) return;
    WmwlSurface *s = h->client_cursor_surface;
    if (s == NULL) return;
    WmwlBuffer *b = cursor_surface_committed_buffer(s);
    if (b == NULL) return;
    int32_t w = 1, ht = 1;
    cursor_surface_logical_size(s, b, &w, &ht);
    int32_t hx = cursor_clamp_hotspot(h->client_cursor_hot_x, w);
    int32_t hy = cursor_clamp_hotspot(h->client_cursor_hot_y, ht);
    double scale = g_proj.active ? g_proj.scale : output_scale_of(h);
    double px = round((h->pointer_x - (double)hx) * scale) / scale;
    double py = round((h->pointer_y - (double)hy) * scale) / scale;
    surface_sync_origins(h);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    draw_cursor_surface_tree(h, s, px, py);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
}

/* Upload the active gamma LUT (three 256-entry u16 ramps -> 256x3 RGBA)
 * once per table change and enable gamma in the fragment shader for this
 * frame. Returns 1 when gamma is active. */
static int gamma_prepare(WmwlHost *h) {
    const uint16_t *tab = gamma_table_current(h);
    if (tab == NULL) {
        h->gamma_draw_enabled = 0;
        return 0;
    }
    uint32_t gen = gamma_generation(h);
    if (!h->gamma_lut_ready || h->gamma_lut_gen != gen) {
        if (h->gamma_lut_tex == 0) glGenTextures(1, &h->gamma_lut_tex);
        glBindTexture(GL_TEXTURE_2D, h->gamma_lut_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        uint8_t lut[3 * 256 * 4];
        for (uint32_t c = 0; c < 3u; c++) {
            for (uint32_t i = 0; i < 256u; i++) {
                uint32_t v = tab[c * 256u + i];
                uint8_t lv = (uint8_t)((v * 255u + 32767u) / 65535u);
                uint8_t *px = &lut[(c * 256u + i) * 4u];
                px[0] = lv; px[1] = lv; px[2] = lv; px[3] = 255u;
            }
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 3, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, lut);
        h->gamma_lut_gen = gen;
        h->gamma_lut_ready = 1;
    }
    h->gamma_draw_enabled = 1;
    return 1;
}

void render_gamma_release(WmwlHost *h) {
    if (h == NULL) return;
    if (h->gamma_lut_tex != 0 && h->gl_ready) glDeleteTextures(1, &h->gamma_lut_tex);
    h->gamma_lut_tex = 0;
    h->gamma_lut_ready = 0;
    h->gamma_draw_enabled = 0;
    h->gamma_lut_gen = 0;
}

/* Draw the whole scene (layer/toplevel/popup/border/bar quads) into whatever
 * framebuffer is currently bound. The caller has configured g_proj (output
 * projection or mirror projection). No presentation: render() swaps the host
 * window surface, and capture hooks render into an offscreen FBO. */
static void draw_scene_cursor(WmwlHost *h, CursorPass cursors) {
    if (cursors == CURSOR_PASS_NONE) return;
    if (client_cursor_presentation(h) != 0 || cursors == CURSOR_PASS_CLIENT) {
        draw_client_cursor(h);
        return;
    }
    int32_t width, height, hot_x, hot_y;
    if (!host_cursor_rgba(h, NULL, 0, &width, &height, &hot_x, &hot_y)) return;
    if (!h->cursor_texture_valid) {
        if (!h->cursor_texture) glGenTextures(1, &h->cursor_texture);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, h->cursor_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, h->cursor_img_rgba);
        h->cursor_texture_valid = 1;
    }
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    /* Shader mode 3 consumes premultiplied RGBA without the shm BGRA swap. */
    draw_quad(h, h->pointer_x - hot_x, h->pointer_y - hot_y, width, height,
              h->cursor_texture, 3, 1, 1, 1, 1, 0, 0, 0, 0, 0);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
}

static void render_scene_run(WmwlHost *h, CursorPass cursors) {
    int vp_w = g_proj.active ? g_proj.mode_w : h->width;
    int vp_h = g_proj.active ? g_proj.mode_h : h->height;
    glViewport(0, 0, vp_w, vp_h);
    /* Output power management "off" (or a disabled head) blanks the output:
     * black, no scene. */
    if (h->output_power_off || !h->output_enabled) {
        h->gamma_draw_enabled = 0;
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        return;
    }
    int gamma_on = gamma_prepare(h);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (gamma_on) draw_raw_solid(h, 0, 0, vp_w, vp_h, 0xFF171A21u);
    else {
        glClearColor(0.09f, 0.10f, 0.13f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }

    /* Session lock: only the lock surfaces are shown, one fullscreen quad per
     * output; bars, toplevels and popups are hidden until unlock. */
    if (h->session_lock != NULL && h->session_lock->active) {
        WmwlLockSurface *ls;
        wl_list_for_each(ls, &h->session_lock->surfaces, link) {
            if (ls->surface == NULL || ls->surface->buffer == NULL || !ls->configured) continue;
            draw_surface_quad(h, ls->surface, 0, 0);
        }
        draw_scene_cursor(h, cursors);
        return;
    }

    WmwlSurface *s;
    for (int l = 0; l <= 1; l++) {
        wl_list_for_each(s, &h->layers[l], link_layer) draw_surface_tree(h, s);
    }
    for (s = wl_container_of(h->stack.prev, s, link_stack); &s->link_stack != &h->stack; s = wl_container_of(s->link_stack.prev, s, link_stack)) {
        draw_surface_tree(h, s);
    }
    wl_list_for_each(s, &h->popups, link_popup) draw_surface_tree(h, s);
    for (int l = 2; l <= 3; l++) {
        wl_list_for_each(s, &h->layers[l], link_layer) draw_surface_tree(h, s);
    }

    /* bar overlay: compositor-drawn, above everything */
    for (int i = 0; i < h->bar_count; i++) {
        WmwlBar *b = &h->bars[i];
        if (b->pixels == NULL || b->w <= 0 || b->h <= 0) continue;
        if (!b->tex_valid) {
            if (b->tex == 0) glGenTextures(1, &b->tex);
            glBindTexture(GL_TEXTURE_2D, b->tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, b->w, b->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, b->pixels);
            b->tex_valid = 1;
        }
        draw_quad(h, (float)b->x, (float)b->y, (float)b->w, (float)b->h, b->tex, 1,
                  1.0f, 1.0f, 1.0f, 1.0f, 0, 0, 0, 0, 0);
    }
    /* Client cursor overlay sits above every scene band and bar. */
    draw_scene_cursor(h, cursors);
}

static void projection_set_mirror_clip(void) {
    if (!g_proj.active || !g_proj.mirror) return;
    /* Crop source elements outside the content rect and keep contain bars
     * free of overhang: raw clip = mapped content rect clamped to target. */
    RawRect cr = projection_map_rect(g_proj.mirror_src_x, g_proj.mirror_src_y,
                                     g_proj.mirror_src_w, g_proj.mirror_src_h);
    int32_t x0 = raw_floor(cr.x0), y0 = raw_floor(cr.y0);
    int32_t x1 = raw_ceil(cr.x1), y1 = raw_ceil(cr.y1);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g_proj.mode_w) x1 = g_proj.mode_w;
    if (y1 > g_proj.mode_h) y1 = g_proj.mode_h;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    g_proj.base_clip = 1;
    g_proj.base_clip_x = x0;
    g_proj.base_clip_y = y0;
    g_proj.base_clip_w = x1 - x0;
    g_proj.base_clip_h = y1 - y0;
}

/* Both GBM scanout and nested presentation must obey the same lock,
 * power, gamma, stacking and cursor policy. Keep global seat geometry intact. */
void render_output_scene(WmwlHost *h, int width, int height, int x, int y,
                         int transform, double scale, WmwlMirror mirror, CursorPass cursors) {
    cursor_surface_sync(h, 0);
    projection_clear();
    if (width > 0 && height > 0) projection_set_output(width, height, x, y, transform, scale, mirror);
    projection_set_mirror_clip();
    render_scene_run(h, cursors);
    projection_clear();
}

static void render_scene(WmwlHost *h, CursorPass cursors) {
    render_output_scene(h, h->width, h->height, h->output_x, h->output_y,
                        h->output_transform, output_scale_of(h), g_output_mirror, cursors);
}

static void host_frame_done(void *data, struct wl_callback *cb, uint32_t time) {
    WmwlHost *h = data;
    (void)time;
    wl_callback_destroy(cb);
    h->host_frame_pending = 0;
}

static const struct wl_callback_listener host_frame_listener = { host_frame_done };

/* One present completed: hand every still-attached buffer back to its client
 * exactly once (busy is the single release token). Shared by the nested and
 * headless present paths and the DRM backend's present loop so all obey the
 * same wl_buffer.release invariant. */
void buffer_release_presented(WmwlHost *h) {
    WmwlBuffer *b, *btmp;
    wl_list_for_each_safe(b, btmp, &h->buffers, link) {
        if (b->busy && b->attached_to != NULL && b->attached_to->buffer == b)
            buffer_send_release(b);
    }
}

/* One logical present for one surface: answer frame callbacks, complete
 * explicit-sync acquire points and fifo/commit-timing barriers. */
static void surface_present(WmwlSurface *s, uint32_t time_ms) {
    surface_send_frame_done(s, time_ms);
    if (s->fifo_barrier || s->pending_buffer != NULL || s->commit_timed)
        NESTED_DEBUG("present surface=%u barrier=%d pending=%d timed=%d\n",
                     (unsigned)s->id, s->fifo_barrier != 0,
                     s->pending_buffer != NULL, s->commit_timed != 0);
    sync_surface_presented(s);
    surface_ext_presented(s);
}

void render(WmwlHost *h) {
    if (h->host_display == NULL) {
        /* Headless: no pixels, but frame callbacks still complete so hosted
         * clients do not stall in tests. A logical present also satisfies
         * explicit-sync points, fifo barriers, presentation feedback and
         * buffer releases. */
        WmwlSurface *s;
        wl_list_for_each(s, &h->surfaces, link) surface_present(s, now_ms());
        presentation_present(h);
        buffer_release_presented(h);
        h->dirty = 0;
        return;
    }
    if (h->egl_surface == EGL_NO_SURFACE || !h->gl_ready) return;

    uint64_t now = now_ns();
    /* At most one frame in flight: the parent's frame callback paces us, so
     * a burst of events coalesces into one present instead of a vsync wait
     * per event. The swap itself is non-blocking (swap interval 0). A client
     * that asked for tearing (wp_tearing_control_v1 async hint) bypasses the
     * pacing. */
    if (!h->tearing_async) {
        if (h->host_frame_pending) {
            if (now - h->host_frame_requested_ns < WM_HOST_FRAME_TIMEOUT_NS) return;
            h->host_frame_pending = 0; /* callback lost: do not stall forever */
        }
        /* Rate limit even without callbacks: a skipped frame stays dirty and
         * the next tick presents the latest state. */
        if (h->last_present_ns != 0 && now - h->last_present_ns < WM_HOST_FRAME_NS / 2ull) return;
    }

    /* The callback must be requested before the swap commits the surface. */
    if (h->host_surface != NULL) {
        struct wl_callback *cb = wl_surface_frame(h->host_surface);
        if (cb != NULL) {
            wl_callback_add_listener(cb, &host_frame_listener, h);
            h->host_frame_pending = 1;
            h->host_frame_requested_ns = now;
        }
    }

    render_scene(h, CURSOR_PASS_CLIENT);

    eglSwapBuffers(h->egl_display, h->egl_surface);
    h->last_present_ns = now;

    int blocked = h->sync_blocked;
    h->sync_blocked = 0;
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        /* A presented frame satisfies the explicit-sync points it carried and
         * clears fifo barriers (a latching deadline passed). */
        surface_present(s, now_ms());
    }
    presentation_present(h);

    buffer_release_presented(h);
    h->dirty = blocked ? 1 : 0;
}
int32_t wmwl_capture_rgba(uint64_t handle, int32_t x, int32_t y, int32_t w, int32_t ht,
                         uint8_t *out, size_t len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL || w <= 0 || ht <= 0) return 0;
    if (len < (size_t)w * 4u * (size_t)ht) return 0;
    return capture_scene_rgba(h, x, y, w, ht, out) ? 1 : 0;
}


/* Pure mirror of the shm buffer bounds check (shm_buffer_fits above), so the
 * native test can compare it with shm_buffer_fits in wayland.blood. */
int32_t wmwl_test_shm_buffer_bounds(int32_t offset, int32_t stride, int32_t height,
                                   int32_t pool_size) {
    if (pool_size < 0) return 0;
    return shm_buffer_fits((size_t)pool_size, offset, stride, height) ? 1 : 0;
}
/* Pure draw-mode mapping for a synthetic buffer: kind WM_BUF_*, a format
 * (wl_shm enum for shm, DRM fourcc for dmabuf) and the single-pixel colour.
 * The native test checks the shm/dmabuf/solid table without a GL context. */
int32_t wmwl_test_buffer_mode(int32_t kind, uint32_t format, uint32_t solid_argb) {
    WmwlBuffer b;
    memset(&b, 0, sizeof b);
    b.kind = kind;
    b.format = format;
    b.solid_argb = solid_argb;
    return buffer_draw_mode(&b);
}
/* Render one toplevel surface tree (without WM borders or sibling windows)
 * into a w x ht offscreen RGBA framebuffer, top-down in `out`. Used by the
 * ext-image-copy-capture foreign-toplevel source. */
int capture_surface_rgba(WmwlHost *h, WmwlSurface *s, int32_t w, int32_t ht, uint8_t *out) {
    if (h == NULL || s == NULL || out == NULL || w <= 0 || ht <= 0) return 0;
    if (!h->gl_ready && !gl_init_headless(h)) return 0;
    projection_clear();
    GLuint tex = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, ht, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        return 0;
    }
    int32_t save_w = h->width, save_h = h->height;
    int32_t save_sx = s->sx, save_sy = s->sy, save_bw = s->border_w;
    int save_wm = s->wm_mapped;
    h->width = w;
    h->height = ht;
    glViewport(0, 0, w, ht);
    gamma_prepare(h);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    s->sx = 0;
    s->sy = 0;
    s->border_w = 0;
    s->wm_mapped = 1;
    draw_surface_tree(h, s);
    s->sx = save_sx;
    s->sy = save_sy;
    s->border_w = save_bw;
    s->wm_mapped = save_wm;
    h->width = save_w;
    h->height = save_h;
    uint8_t *tmp = malloc((size_t)w * (size_t)ht * 4u);
    if (tmp == NULL) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        return 0;
    }
    glReadPixels(0, 0, w, ht, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
    for (int32_t row = 0; row < ht; row++) {
        int32_t src = ht - 1 - row;
        memcpy(out + (size_t)row * (size_t)w * 4u,
               tmp + (size_t)src * (size_t)w * 4u, (size_t)w * 4u);
    }
    free(tmp);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    return 1;
}

/* Render the scene into an offscreen RGBA framebuffer and copy the region
 * (x, y, w, ht), top-down, into `out`. Works nested (EGL surface current) and
 * headless (surfaceless EGL context created on demand). `upright` renders the
 * visible desktop axes at full pixel density without the output transform;
 * otherwise the raw scanout (including its transform) is inspected. */
static int capture_frame(WmwlHost *h, int32_t x, int32_t y, int32_t w, int32_t ht,
                         uint8_t *out, CursorPass cursors, int upright) {
    if (h == NULL || out == NULL) return 0;
    int width = upright ? capture_width(h) : h->width;
    int height = upright ? capture_height(h) : h->height;
    if (width <= 0 || height <= 0) return 0;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (w <= 0 || w > width - x) w = width - x;
    if (ht <= 0 || ht > height - y) ht = height - y;
    if (w <= 0 || ht <= 0) return 0;
    if (!h->gl_ready && !gl_init_headless(h)) return 0;

    GLuint tex = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        return 0;
    }

    render_output_scene(h, width, height, h->output_x, h->output_y,
                        upright ? WL_OUTPUT_TRANSFORM_NORMAL : h->output_transform,
                        output_scale_of(h), g_output_mirror, cursors);

    size_t full = (size_t)width * 4u * (size_t)height;
    uint8_t *tmp = malloc(full);
    if (tmp == NULL) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        return 0;
    }
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
    /* GL rows are bottom-up; hand the caller a top-down image. */
    for (int32_t row = 0; row < ht; row++) {
        int32_t src = height - 1 - (y + row);
        memcpy(out + (size_t)row * (size_t)w * 4u,
               tmp + (size_t)src * (size_t)width * 4u + (size_t)x * 4u,
               (size_t)w * 4u);
    }
    free(tmp);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    return 1;
}

/* Renderer probes inspect the actual scanout, including its transform. */
int capture_scene_rgba(WmwlHost *h, int32_t x, int32_t y, int32_t w, int32_t ht, uint8_t *out) {
    return capture_frame(h, x, y, w, ht, out, CURSOR_PASS_CLIENT, 0);
}

int capture_scene_with_cursor(WmwlHost *h, int32_t x, int32_t y, int32_t w, int32_t ht,
                              uint8_t *out, CursorPass cursors) {
    return capture_frame(h, x, y, w, ht, out, cursors, 1);
}

/* Write a top-down RGBA image into a client dmabuf wl_buffer. The buffer's
 * EGLImage is imported through dmabuf_texture(), attached to an offscreen FBO
 * and filled with a single textured quad. EGL/DRM buffer row 0 is the top
 * row, while the renderer's shader normally maps output y=0 to GL's top
 * (texture v=1); drawing the quad with a negative height inverts that once so
 * the captured frame lands upright in the client's memory. */
int capture_rgba_to_dmabuf(WmwlHost *h, WmwlBuffer *b, int32_t w, int32_t ht,
                           const uint8_t *rgba) {
    if (h == NULL || b == NULL || rgba == NULL || w <= 0 || ht <= 0) return 0;
    if (b->kind != WM_BUF_DMABUF || b->w != w || b->h != ht) return 0;
    if (!h->gl_ready && !gl_init_headless(h)) return 0;
    projection_clear();
    GLuint dst = dmabuf_texture(b);
    if (dst == 0) return 0;
    GLuint tex = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, ht, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &tex);
        return 0;
    }
    GLint save_vp[4];
    glGetIntegerv(GL_VIEWPORT, save_vp);
    GLboolean blend_was = glIsEnabled(GL_BLEND);
    int32_t save_w = h->width, save_h = h->height;
    int save_gamma = h->gamma_draw_enabled;
    h->width = w;
    h->height = ht;
    h->gamma_draw_enabled = 0;
    glViewport(0, 0, w, ht);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    draw_quad_uv(h, 0.0f, (float)ht, (float)w, -(float)ht, tex, WM_DRAW_RGBA,
                 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0, 0, 0, 0, 0);
    glFinish();
    if (blend_was) glEnable(GL_BLEND);
    h->gamma_draw_enabled = save_gamma;
    h->width = save_w;
    h->height = save_h;
    glViewport(save_vp[0], save_vp[1], save_vp[2], save_vp[3]);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    return 1;
}

/* Every visible node of a cursor surface tree must have a usable texture
 * before export. Unsupported dmabuf formats/modifiers fail here instead of
 * silently leaving holes that would differ from the on-scene cursor. */
static int cursor_tree_textures_ready(WmwlSurface *s) {
    if (s == NULL) return 1;
    WmwlBuffer *b = cursor_surface_committed_buffer(s);
    if (b == NULL) return 1; /* hidden subtree: draw_cursor_surface_tree skips it */
    if (b->kind == WM_BUF_DMABUF) {
        if (dmabuf_texture(b) == 0) return 0;
    } else if (buffer_texture(b) == 0) {
        return 0;
    }
    WmwlSurface *child;
    wl_list_for_each(child, &s->subsurfaces, link_sub) {
        if (!cursor_tree_textures_ready(child)) return 0;
    }
    return 1;
}

/* Render a committed cursor surface tree into an offscreen RGBA framebuffer
 * using the same cursor overlay draw path as render_scene (premultiplied
 * ONE/ONE_MINUS_SRC_ALPHA blending, buffer transform/scale/viewporter source,
 * alpha modifier, child stacking). Used by host_cursor_rgba when any node is
 * dmabuf-backed; shm/solid-only trees keep the direct software export. */
int capture_cursor_tree_rgba(WmwlHost *h, WmwlSurface *root,
                             int32_t box_x, int32_t box_y,
                             int32_t cw, int32_t ch, uint8_t *out) {
    if (h == NULL || root == NULL || out == NULL || cw <= 0 || ch <= 0) return 0;
    if (cw > WM_MAX_BUFFER_DIM || ch > WM_MAX_BUFFER_DIM
        || (int64_t)cw * (int64_t)ch > WM_MAX_BUFFER_PIXELS) return 0;
    if (!h->gl_ready && !gl_ensure(h)) return 0;
    if (!cursor_tree_textures_ready(root)) return 0;

    GLint save_fbo = 0, save_vp[4] = { 0, 0, 0, 0 }, save_scissor[4] = { 0, 0, 0, 0 };
    GLint save_src_rgb = 0, save_dst_rgb = 0, save_src_a = 0, save_dst_a = 0;
    GLint save_active_tex = 0, save_pack = 4;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &save_fbo);
    glGetIntegerv(GL_VIEWPORT, save_vp);
    glGetIntegerv(GL_SCISSOR_BOX, save_scissor);
    glGetIntegerv(GL_BLEND_SRC_RGB, &save_src_rgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &save_dst_rgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &save_src_a);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &save_dst_a);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &save_active_tex);
    glGetIntegerv(GL_PACK_ALIGNMENT, &save_pack);
    int scissor_was = glIsEnabled(GL_SCISSOR_TEST);
    int blend_was = glIsEnabled(GL_BLEND);

    GLuint tex = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, cw, ch, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    int ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    uint8_t *tmp = ok ? malloc((size_t)cw * (size_t)ch * 4u) : NULL;
    if (tmp == NULL) ok = 0;
    if (ok) {
        RenderProjection save_proj = g_proj;
        memset(&g_proj, 0, sizeof g_proj);
        int32_t save_w = h->width, save_h = h->height;
        int save_gamma = h->gamma_draw_enabled;
        h->width = cw;
        h->height = ch;
        h->gamma_draw_enabled = 0;
        glViewport(0, 0, cw, ch);
        glDisable(GL_SCISSOR_TEST);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        draw_cursor_surface_tree(h, root, -(double)box_x, -(double)box_y);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, cw, ch, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
        for (int32_t row = 0; row < ch; row++) {
            int32_t src = ch - 1 - row;
            memcpy(out + (size_t)row * (size_t)cw * 4u,
                   tmp + (size_t)src * (size_t)cw * 4u, (size_t)cw * 4u);
        }
        h->gamma_draw_enabled = save_gamma;
        h->width = save_w;
        h->height = save_h;
        g_proj = save_proj;
    }
    free(tmp);
    glBindFramebuffer(GL_FRAMEBUFFER, save_fbo);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    glViewport(save_vp[0], save_vp[1], save_vp[2], save_vp[3]);
    glScissor(save_scissor[0], save_scissor[1], save_scissor[2], save_scissor[3]);
    if (scissor_was) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    glBlendFuncSeparate((GLenum)save_src_rgb, (GLenum)save_dst_rgb,
                        (GLenum)save_src_a, (GLenum)save_dst_a);
    if (blend_was) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    glActiveTexture((GLenum)save_active_tex);
    glPixelStorei(GL_PACK_ALIGNMENT, save_pack);
    return ok ? 1 : 0;
}

