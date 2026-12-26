/* Exercise the production submit and teardown code with fake device calls.
 * A memfd backs two dumb buffers. Link with section GC to omit session code. */
#include "../instantwm/wayland_drm.c"
#include <assert.h>

WmwlHost g_host;
static int sink, imports, closes, releases, created, destroyed, removed;
static uint32_t visible;
static int reject_import, reject_commit;
static struct gbm_bo *buffer;

uint32_t wmwl_drm_transfer_route(uint32_t local, uint32_t linear, uint32_t importable,
                                 uint32_t usb, uint32_t failed) {
    /* Only the retry edge enters Blood from submit. Its full truth table
     * is checked in drm_routes_tests.blood. */
    assert(!local && linear && importable && !usb && failed);
    return DRM_COPY;
}

void render_output_scene(WmwlHost *h, int width, int height, int x, int y, int transform,
                         double scale, WmwlMirror mirror, CursorPass cursors) {}
EGLBoolean eglSwapBuffers(EGLDisplay display, EGLSurface surface) { return EGL_TRUE; }
struct gbm_bo *gbm_surface_lock_front_buffer(struct gbm_surface *surface) { return buffer; }
void gbm_surface_release_buffer(struct gbm_surface *surface, struct gbm_bo *bo) { ++releases; }
union gbm_bo_handle gbm_bo_get_handle(struct gbm_bo *bo) { return (union gbm_bo_handle){.u32 = 99}; }
uint32_t gbm_bo_get_stride(struct gbm_bo *bo) { return 4; }
uint32_t gbm_bo_get_width(struct gbm_bo *bo) { return 1; }
uint32_t gbm_bo_get_height(struct gbm_bo *bo) { return 1; }
uint32_t gbm_bo_get_format(struct gbm_bo *bo) { return GBM_FORMAT_XRGB8888; }
int gbm_bo_get_plane_count(struct gbm_bo *bo) { return 1; }
uint32_t gbm_bo_get_offset(struct gbm_bo *bo, int plane) { return 0; }
uint64_t gbm_bo_get_modifier(struct gbm_bo *bo) { return DRM_FORMAT_MOD_LINEAR; }
int gbm_bo_get_fd(struct gbm_bo *bo) { return dup(sink); }

int drmPrimeFDToHandle(int fd, int prime, uint32_t *handle) {
    assert(fd == sink && prime >= 0 && prime != sink);
    ++imports;
    *handle = 77;
    return reject_import ? -1 : 0;
}
int drmCloseBufferHandle(int fd, uint32_t handle) {
    assert(fd == sink && handle == 77);
    ++closes;
    return 0;
}
int drmModeAddFB2(int fd, uint32_t w, uint32_t h, uint32_t format, const uint32_t handles[4],
                  const uint32_t pitches[4], const uint32_t offsets[4], uint32_t *id, uint32_t flags) {
    assert(fd == sink && handles[0] == 77);
    *id = 70;
    return 0;
}
int drmModeAddFB(int fd, uint32_t w, uint32_t h, uint8_t depth, uint8_t bpp,
                 uint32_t pitch, uint32_t handle, uint32_t *id) {
    assert(fd == sink && pitch == 8 && handle <= 2);
    *id = handle;
    return 0;
}
int drmModeRmFB(int fd, uint32_t id) {
    assert(fd == sink);
    ++removed;
    return 0;
}
int drmIoctl(int fd, unsigned long request, void *arg) {
    assert(fd == sink);
    if (request == DRM_IOCTL_MODE_CREATE_DUMB) {
        struct drm_mode_create_dumb *create = arg;
        create->handle = ++created;
        create->pitch = 8;
        create->size = getpagesize();
    } else if (request == DRM_IOCTL_MODE_MAP_DUMB) {
        struct drm_mode_map_dumb *map = arg;
        map->offset = (map->handle - 1) * getpagesize();
    } else {
        assert(request == DRM_IOCTL_MODE_DESTROY_DUMB);
        ++destroyed;
    }
    return 0;
}
int drmModeSetCrtc(int fd, uint32_t crtc, uint32_t fb, uint32_t x, uint32_t y,
                   uint32_t *connectors, int count, drmModeModeInfoPtr mode) {
    assert(fd == sink && crtc == 11 && *connectors == 12 && fb != visible);
    if (reject_commit) return -1;
    visible = fb;
    return 0;
}
void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, void *out) {
    memcpy(out, (uint8_t[]){1,2,3,255}, 4);
}
GLenum glGetError(void) { return GL_NO_ERROR; }

int main(void) {
    sink = memfd_create("kms-transfer", MFD_CLOEXEC);
    assert(sink >= 0 && !ftruncate(sink, 2 * getpagesize()));
    WmDrm d = {.drm_fd = -1};
    d.conns[0] = (WmDrmConn){.fd = sink, .id = 12, .legacy = 1, .name = "card1-test"};
    d.crtcs[0].id = 11;
    WmDrmOut o = {.fd = sink, .width = 1, .height = 1, .route = DRM_PRIME};
    buffer = (void *)&d;
    assert(drm_submit_head(&d, &g_host, &o));
    assert(visible == 70 && o.front == buffer && imports == 1 && closes == 1);
    buffer = (void *)&o;
    reject_import = reject_commit = 1;
    assert(!drm_submit_head(&d, &g_host, &o));
    assert(o.route == DRM_COPY && visible == 70 && o.front == (void *)&d && releases == 1);
    reject_commit = 0;
    assert(drm_submit_head(&d, &g_host, &o));
    assert(visible == 1 && !o.front && releases == 2);
    assert(!memcmp(o.copies[o.current_copy].pixels, (uint8_t[]){3,2,1,255}, 4));
    assert(drm_submit_head(&d, &g_host, &o) && visible == 2);
    assert(drm_submit_head(&d, &g_host, &o) && visible == 1);
    drm_release_scanout(&d, &o);
    assert(created == 2 && destroyed == 2 && removed == 3 && !d.fb_count && imports == 2);
    /* The old probe owns two seat descriptors and the next borrows one. */
    int second = dup(sink);
    assert(second >= 0);
    drm_track_dev(&d, sink, 1);
    drm_track_dev(&d, second, 2);
    d.cards[0].fd = sink;
    d.cards[1].fd = second;
    d.card_count = 2;
    WmDrm next = {.card_count = 1};
    next.cards[0].fd = second;
    drm_close_unshared(&d, &d, &next);
    assert(fcntl(sink, F_GETFD) == -1 && errno == EBADF);
    assert(fcntl(second, F_GETFD) >= 0 && d.dev_count == 1);
    drm_close_unshared(&d, &next, NULL);
    assert(fcntl(second, F_GETFD) == -1 && errno == EBADF && !d.dev_count);
    puts("DRM transfer, failure recovery and teardown passed");
}
