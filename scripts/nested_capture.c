/*
 * nested_capture.c - capture one output from instantWM's inner Wayland display
 * via zwlr_screencopy_manager_v1 and write a P6 PPM.
 *
 * Used by scripts/check_nested_session.sh to verify that tag-hidden XWayland
 * clients really disappear from the composited scene (the parent headless
 * Weston has no screencopy, and grim expects a different shm setup).
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wayland_protocols.h"

static struct wl_display *display;
static struct wl_registry *registry;
static struct wl_shm *shm;
static struct wl_output *output;
static struct wl_proxy *manager;
static const char *out_path;

struct FrameState {
    int ready;
    int failed;
    int have_buffer;
    uint32_t format;
    int32_t width, height, stride;
    struct wl_buffer *buffer;
    uint8_t *data;
    size_t size;
};

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *iface, uint32_t version) {
    (void)data;
    if (strcmp(iface, wl_shm_interface.name) == 0 && shm == NULL)
        shm = wl_registry_bind(reg, name, &wl_shm_interface, version < 1 ? version : 1);
    else if (strcmp(iface, wl_output_interface.name) == 0 && output == NULL)
        output = wl_registry_bind(reg, name, &wl_output_interface, version < 4 ? version : 4);
    else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0 && manager == NULL)
        manager = (struct wl_proxy *)wl_registry_bind(
            reg, name, &zwlr_screencopy_manager_v1_interface,
            version < 3 ? version : 3);
}
static const struct wl_registry_listener reg_listener = { registry_global, NULL };

static int write_ppm(const struct FrameState *f) {
    FILE *fp = fopen(out_path, "wb");
    if (fp == NULL) return 0;
    int ok = fprintf(fp, "P6\n%d %d\n255\n", f->width, f->height) > 0;
    for (int32_t row = 0; ok && row < f->height; row++) {
        const uint8_t *src = f->data + (size_t)row * (size_t)f->stride;
        for (int32_t col = 0; col < f->width; col++) {
            /* ARGB8888/XRGB8888 little-endian bytes are B, G, R, A. */
            uint8_t rgb[3] = { src[col * 4 + 2], src[col * 4 + 1], src[col * 4 + 0] };
            ok = fwrite(rgb, 1, sizeof rgb, fp) == sizeof rgb;
        }
    }
    if (fclose(fp) != 0) ok = 0;
    return ok;
}

static void frame_buffer(void *data, struct wl_proxy *frame, uint32_t format,
                         int32_t width, int32_t height, int32_t stride) {
    struct FrameState *f = data;
    if (f->have_buffer || shm == NULL || width <= 0 || height <= 0 || stride <= 0) return;
    if (format != WL_SHM_FORMAT_ARGB8888 && format != WL_SHM_FORMAT_XRGB8888) return;
    f->format = format;
    f->width = width;
    f->height = height;
    f->stride = stride;
    f->size = (size_t)stride * (size_t)height;
    int fd = memfd_create("nested-capture", MFD_CLOEXEC);
    if (fd < 0) return;
    if (ftruncate(fd, (off_t)f->size) != 0) { close(fd); return; }
    f->data = mmap(NULL, f->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (f->data == MAP_FAILED) { f->data = NULL; close(fd); return; }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)f->size);
    close(fd);
    if (pool == NULL) return;
    f->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, format);
    wl_shm_pool_destroy(pool);
    if (f->buffer == NULL) return;
    f->have_buffer = 1;
    wl_proxy_marshal_flags(frame, 0 /* copy */, NULL,
                           wl_proxy_get_version(frame), 0, f->buffer);
}

static void frame_flags(void *data, struct wl_proxy *frame, uint32_t flags) { (void)data; (void)frame; (void)flags; }
static void frame_ready(void *data, struct wl_proxy *frame, uint32_t tv_sec_hi,
                        uint32_t tv_sec_lo, uint32_t tv_nsec) {
    (void)frame; (void)tv_sec_hi; (void)tv_sec_lo; (void)tv_nsec;
    ((struct FrameState *)data)->ready = 1;
}
static void frame_failed(void *data, struct wl_proxy *frame) {
    (void)frame;
    ((struct FrameState *)data)->failed = 1;
}
static void frame_damage(void *data, struct wl_proxy *frame, uint32_t x, uint32_t y,
                         uint32_t w, uint32_t h) { (void)data; (void)frame; (void)x; (void)y; (void)w; (void)h; }
/* v3 can advertise both SHM and DMA-BUF for the same frame. The latter
 * is an alternative format offer, not a failed SHM copy. */
static void frame_dmabuf(void *data, struct wl_proxy *frame, uint32_t format,
                         uint32_t width, uint32_t height) {
    (void)data; (void)frame; (void)format; (void)width; (void)height;
}
static void frame_buffer_done(void *data, struct wl_proxy *frame) { (void)data; (void)frame; }
static void (*frame_listener[])(void) = {
    (void (*)(void))frame_buffer, (void (*)(void))frame_flags,
    (void (*)(void))frame_ready, (void (*)(void))frame_failed,
    (void (*)(void))frame_damage, (void (*)(void))frame_dmabuf,
    (void (*)(void))frame_buffer_done,
};

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: %s OUT.ppm\n", argv[0]); return 2; }
    out_path = argv[1];
    display = wl_display_connect(NULL);
    if (display == NULL) { fprintf(stderr, "capture: no WAYLAND_DISPLAY (%s)\n", getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "(unset)"); return 2; }
    registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &reg_listener, NULL);
    int rt = wl_display_roundtrip(display);
    if (rt < 0 || shm == NULL || output == NULL || manager == NULL) {
        fprintf(stderr, "capture: roundtrip=%d shm=%p output=%p manager=%p\n",
                rt, (void *)shm, (void *)output, (void *)manager);
        return 2;
    }
    struct FrameState f = { 0 };
    struct wl_proxy *frame = wl_proxy_marshal_flags(manager, 0 /* capture_output */,
                                                    &zwlr_screencopy_frame_v1_interface,
                                                    wl_proxy_get_version(manager), 0, NULL,
                                                    0, output);
    if (frame == NULL) return 2;
    wl_proxy_add_listener(frame, frame_listener, &f);
    if (wl_display_roundtrip(display) < 0) return 2;
    for (int i = 0; !f.ready && !f.failed && i < 40; i++) {
        if (wl_display_dispatch(display) < 0) return 2;
    }
    int ok = f.ready && !f.failed && f.have_buffer && write_ppm(&f);
    if (f.data != NULL) munmap(f.data, f.size);
    if (f.buffer != NULL) wl_buffer_destroy(f.buffer);
    wl_proxy_destroy(frame);
    wl_display_disconnect(display);
    if (!ok) { fprintf(stderr, "capture: screencopy failed\n"); return 1; }
    return 0;
}
