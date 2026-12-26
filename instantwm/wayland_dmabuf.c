/*
 * wayland_dmabuf.c - linux-dmabuf-v1 import/feedback and linux-drm-syncobj-v1.
 *
 * dmabuf: the host advertises exactly the format/modifier pairs its GL stack
 * can import (probed through EGL_EXT_image_dma_buf_import[_modifiers]), sends
 * the v4 feedback tranche and imports client planes with eglCreateImageKHR.
 * Without dma-buf import support no formats are advertised and clients fall
 * back to wl_shm.
 *
 * explicit sync: wp_linux_drm_syncobj_surface_v1 acquire/release points are
 * double-buffered on the wl_surface; a surface with an unsignalled acquire
 * point is not composited (and stays dirty) until a poll on the timeline fd
 * wakes the loop. Release points are signalled after the frame was presented,
 * when a newer commit supersedes them, and when the surface is destroyed.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <GLES2/gl2ext.h>

#include "linux-dmabuf-v1-server-protocol.h"
#include "linux-drm-syncobj-v1-server-protocol.h"
#include "wayland-drm-server-protocol.h"

/* Defined with the import checks below; used for the scanout tranche filter. */
static int fourcc_rgb_bpp(uint32_t format);
/* Feedback wire helpers (defined above the protocol handlers). */
static void dmabuf_feedback_send_device(struct wl_resource *res, dev_t dev, int target);

/* ------------------------------------------------------------------------- */
/* Format probing                                                             */
/* ------------------------------------------------------------------------- */

/* Wire encoders shared by feedback_send and the native encoding tests. */
static size_t dmabuf_encode_format_entry(uint8_t *out, uint32_t format, uint64_t modifier) {
    uint32_t pad = 0;
    memcpy(out, &format, 4);
    memcpy(out + 4, &pad, 4);
    memcpy(out + 8, &modifier, 8);
    return 16u;
}

static size_t dmabuf_encode_device(uint8_t *out, size_t cap, dev_t device) {
    if (out == NULL || cap < sizeof device) return 0;
    memcpy(out, &device, sizeof device);
    return sizeof device;
}

static PFNEGLCREATEIMAGEKHRPROC p_eglCreateImage;
static PFNEGLDESTROYIMAGEKHRPROC p_eglDestroyImage;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC p_glEGLImageTargetTexture;

static void *egl_proc(const char *name) {
    return (void *)eglGetProcAddress(name);
}

/* Extension names overlap, notably EGL_EXT_device_drm and its
 * render-node sibling. Only whole tokens authorize a device query. */
static int egl_extension(const char *list, const char *name) {
    size_t len = strlen(name);
    if (!list || !len) return 0;
    for (const char *p = list; (p = strstr(p, name)) != NULL; p += len)
        if ((p == list || p[-1] == ' ') && (p[len] == ' ' || !p[len])) return 1;
    return 0;
}

static int dmabuf_format_priority(uint32_t format) {
    if (format == DRM_FORMAT_ARGB8888 || format == DRM_FORMAT_XRGB8888) return 0;
    if (format == DRM_FORMAT_ABGR8888 || format == DRM_FORMAT_XBGR8888) return 1;
    if (fourcc_rgb_bpp(format) == 4) return 2;
    return 3;
}

/* Fill `out` with up to `cap` indices into `fmts`, prioritizing core 32-bit
 * RGB formats so drivers reporting >32 formats cannot evict ARGB8888/XRGB8888. */
static int dmabuf_select_format_indices(const EGLint *fmts, int count, int *out, int cap) {
    int written = 0;
    for (int prio = 0; prio <= 3 && written < cap; prio++) {
        for (int i = 0; i < count && written < cap; i++) {
            if (dmabuf_format_priority((uint32_t)fmts[i]) == prio) out[written++] = i;
        }
    }
    return written;
}

/* Filter out external-only modifiers and keep up to `cap` modifiers, placing
 * DRM_FORMAT_MOD_LINEAR first when supported so >16-modifier drivers cannot
 * drop it. */
static int dmabuf_select_modifiers(const EGLuint64KHR *mods, const EGLBoolean *external,
                                   int count, uint64_t *out, int cap) {
    if (cap <= 0) return 0;
    int kept = 0;
    for (int m = 0; m < count; m++) {
        if (external != NULL && external[m]) continue;
        if ((uint64_t)mods[m] == DRM_FORMAT_MOD_LINEAR) {
            out[kept++] = DRM_FORMAT_MOD_LINEAR;
            break;
        }
    }
    for (int m = 0; m < count && kept < cap; m++) {
        if (external != NULL && external[m]) continue;
        uint64_t mod = (uint64_t)mods[m];
        if (mod == DRM_FORMAT_MOD_LINEAR) continue;
        out[kept++] = mod;
    }
    return kept;
}

void dmabuf_probe(WmwlHost *h) {
    if (h->dmabuf_probed) return;
    /* Headless hosts have no EGL display until GL is needed; create it so the
     * advertised table reflects what the renderer can actually import. */
    if (h->egl_display == EGL_NO_DISPLAY && !gl_ensure(h)) return; /* retry later */
    if (h->egl_display == EGL_NO_DISPLAY) return; /* retry once GL exists */
    h->dmabuf_probed = 1;
    h->dmabuf_format_count = 0;
    const char *ext = eglQueryString(h->egl_display, EGL_EXTENSIONS);
    if (!egl_extension(ext, "EGL_EXT_image_dma_buf_import")) {
        fprintf(stderr, "instantwm: EGL_EXT_image_dma_buf_import unavailable; clients will use wl_shm\n");
        return;
    }
    h->dmabuf_import_ok = 1;
    h->dmabuf_modifiers_ok = egl_extension(ext, "EGL_EXT_image_dma_buf_import_modifiers");

    if (h->dmabuf_modifiers_ok) {
        PFNEGLQUERYDMABUFFORMATSEXTPROC query_formats =
            (PFNEGLQUERYDMABUFFORMATSEXTPROC)egl_proc("eglQueryDmaBufFormatsEXT");
        PFNEGLQUERYDMABUFMODIFIERSEXTPROC query_mods =
            (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)egl_proc("eglQueryDmaBufModifiersEXT");
        if (query_formats == NULL || query_mods == NULL) { h->dmabuf_modifiers_ok = 0; return; }
        EGLint n = 0;
        if (!query_formats(h->egl_display, 0, NULL, &n) || n <= 0) {
            fprintf(stderr, "instantwm: eglQueryDmaBufFormatsEXT returned no formats\n");
            return;
        }
        EGLint *fmts = calloc((size_t)n, sizeof *fmts);
        int *order = calloc((size_t)n, sizeof *order);
        if (fmts == NULL || order == NULL) { free(fmts); free(order); return; }
        EGLint capacity = n;
        if (!query_formats(h->egl_display, capacity, fmts, &n) || n <= 0 || n > capacity) {
            free(fmts); free(order); return;
        }
        int selected = dmabuf_select_format_indices(fmts, (int)n, order, (int)n);
        for (int s = 0; s < selected && h->dmabuf_format_count < 32; s++) {
            EGLint fmt = fmts[order[s]];
            EGLint mcount = 0;
            if (!query_mods(h->egl_display, fmt, 0, NULL, NULL, &mcount)) continue;
            if (mcount <= 0) continue;
            EGLuint64KHR *mods = calloc((size_t)mcount, sizeof *mods);
            EGLBoolean *external = calloc((size_t)mcount, sizeof *external);
            if (mods == NULL || external == NULL) { free(mods); free(external); continue; }
            EGLint mod_capacity = mcount;
            if (!query_mods(h->egl_display, fmt, mod_capacity, mods, external, &mcount) ||
                mcount <= 0 || mcount > mod_capacity) {
                free(mods); free(external); continue;
            }
            int idx = h->dmabuf_format_count;
            int kept = dmabuf_select_modifiers(mods, external, (int)mcount,
                                               h->dmabuf_mods[idx], 16);
            free(mods);
            free(external);
            if (kept > 0) {
                h->dmabuf_formats[idx] = (uint32_t)fmt;
                h->dmabuf_mod_counts[idx] = kept;
                h->dmabuf_format_count++;
            }
        }
        free(order);
        free(fmts);
        if (h->dmabuf_format_count == 0) {
            fprintf(stderr, "instantwm: dmabuf probe kept 0 importable formats (driver reported %d)\n", (int)n);
        }
    } else {
        /* Legacy import: only single-plane formats with an implicit
         * modifier. ARGB8888/XRGB8888 are the ones every driver accepts. */
        static const uint32_t legacy[] = { DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888 };
        for (size_t i = 0; i < sizeof legacy / sizeof legacy[0]; i++) {
            h->dmabuf_formats[h->dmabuf_format_count] = legacy[i];
            h->dmabuf_mod_counts[h->dmabuf_format_count] = 1;
            h->dmabuf_mods[h->dmabuf_format_count][0] = DRM_FORMAT_MOD_LINEAR;
            h->dmabuf_format_count++;
        }
    }
}

/* dev_t of a real DRM character device at `path`, or 0. */
static dev_t dmabuf_drm_node(const char *path);

/* dev_t of the DRM node behind the EGL display, or 0 when the platform does
 * not expose one (the Wayland platform under a software driver, for
 * example). */
static dev_t dmabuf_egl_device(WmwlHost *h) {
    if (h->egl_display == EGL_NO_DISPLAY) return 0;
    PFNEGLQUERYDISPLAYATTRIBEXTPROC query_attr =
        (PFNEGLQUERYDISPLAYATTRIBEXTPROC)egl_proc("eglQueryDisplayAttribEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC query_dev_str =
        (PFNEGLQUERYDEVICESTRINGEXTPROC)egl_proc("eglQueryDeviceStringEXT");
    if (query_attr == NULL || query_dev_str == NULL) return 0;
    EGLAttrib dev = 0;
    if (!query_attr(h->egl_display, EGL_DEVICE_EXT, &dev) || dev == 0) return 0;
    EGLDeviceEXT edev = (EGLDeviceEXT)(uintptr_t)dev;
    /* Mesa's Wayland platform fills EGL_DEVICE_EXT even for a software
     * display, where the device is not a DRM device; only query a node path
     * when the device advertises the matching EGL_EXT_device_drm* extension,
     * preferring the render node over the primary node. */
    const char *dext = query_dev_str(edev, EGL_EXTENSIONS);
    if (dext == NULL) return 0;
    const char *path = NULL;
    if (egl_extension(dext, "EGL_EXT_device_drm_render_node"))
        path = query_dev_str(edev, EGL_DRM_RENDER_NODE_FILE_EXT);
    if (path == NULL && egl_extension(dext, "EGL_EXT_device_drm"))
        path = query_dev_str(edev, EGL_DRM_DEVICE_FILE_EXT);
    return dmabuf_drm_node(path);
}

/* dev_t of a real DRM character device at `path`, or 0. */
static dev_t dmabuf_drm_node(const char *path) {
    if (path == NULL || path[0] == 0) return 0;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISCHR(st.st_mode)) return 0;
    drmDevicePtr dev = NULL;
    if (drmGetDeviceFromDevId(st.st_rdev, 0, &dev) != 0 || dev == NULL) return 0;
    drmFreeDevice(&dev);
    return st.st_rdev;
}

/* dev_t of a usable DRM node: the render node opened for explicit sync (or
 * $INSTANTWM_DRM_NODE), then the usual /dev/dri entries. 0 when the machine
 * has no DRM device at all. */
static dev_t dmabuf_node_device(WmwlHost *h) {
    if (h->drm_fd >= 0) {
        struct stat st;
        if (fstat(h->drm_fd, &st) == 0 && S_ISCHR(st.st_mode)) return st.st_rdev;
    }
    const char *env = getenv("INSTANTWM_DRM_NODE");
    static const char *const candidates[] = { "/dev/dri/renderD128", "/dev/dri/card0" };
    for (size_t i = 0; i <= sizeof candidates / sizeof candidates[0]; i++) {
        const char *path = i == 0 ? env : candidates[i - 1];
        dev_t dev = dmabuf_drm_node(path);
        if (dev != 0) return dev;
    }
    return 0;
}

/* wl_drm carries the fourcc alone. It leaves the layout implicit,
 * unlike linux-dmabuf's explicit format/modifier table. */
int dmabuf_format_supported(WmwlHost *h, uint32_t format) {
    dmabuf_probe(h);
    for (int i = 0; i < h->dmabuf_format_count; ++i)
        if (h->dmabuf_formats[i] == format) return 1;
    return 0;
}

/* Whether (format, modifier) is in the advertised import set. Exported for the
 * create-time validation and the tests. */
int dmabuf_supported(WmwlHost *h, uint32_t format, uint64_t modifier) {
    dmabuf_probe(h);
    for (int i = 0; i < h->dmabuf_format_count; i++) {
        if (h->dmabuf_formats[i] != format) continue;
        for (int m = 0; m < h->dmabuf_mod_counts[i]; m++) {
            if (h->dmabuf_mods[i][m] == modifier) return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Feedback                                                                   */
/* ------------------------------------------------------------------------- */

static void feedback_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zwp_linux_dmabuf_feedback_v1_interface feedback_impl = {
    .destroy = feedback_destroy_req,
};

static void dmabuf_feedback_send_device(struct wl_resource *res, dev_t dev, int target) {
    uint8_t devbuf[sizeof(dev_t)];
    size_t devlen = dmabuf_encode_device(devbuf, sizeof devbuf, dev);
    struct wl_array array;
    wl_array_init(&array);
    void *slot = devlen > 0 ? wl_array_add(&array, devlen) : NULL;
    if (slot != NULL) memcpy(slot, devbuf, devlen);
    if (target) zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(res, &array);
    else zwp_linux_dmabuf_feedback_v1_send_main_device(res, &array);
    wl_array_release(&array);
}

/* Emit one preference tranche. The format table indexes are 16-bit indices
 * into the table sent above; `indices` are table entry indices. */
static void dmabuf_feedback_send_tranche(struct wl_resource *res, dev_t dev,
                                         uint32_t flags, const uint16_t *indices,
                                         int count) {
    dmabuf_feedback_send_device(res, dev, 1);
    struct wl_array array;
    wl_array_init(&array);
    for (int i = 0; i < count; i++) {
        uint16_t *ix = wl_array_add(&array, sizeof *ix);
        if (ix != NULL) *ix = indices[i];
    }
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(res, &array);
    wl_array_release(&array);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(res, flags);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(res);
}

static void feedback_send(WmwlHost *h, struct wl_resource *res) {
    dev_t main_dev = h->dmabuf_main_device;
    /* v4 requires a real main device (clients open it to pick their GPU). A
     * zero dev_t makes Mesa try /dev/char/0:0 and fail EGL init, so never
     * marshal one: dmabuf_register only advertises v4 when a node exists. */
    if (main_dev == 0) {
        zwp_linux_dmabuf_feedback_v1_send_done(res);
        return;
    }
    int entries = 0;
    for (int i = 0; i < h->dmabuf_format_count; i++) entries += h->dmabuf_mod_counts[i];
    size_t size = (size_t)entries * 16u;
    int fd = memfd_create("instantwm-dmabuf-feedback", MFD_CLOEXEC);
    if (fd < 0 || (size > 0 && ftruncate(fd, (off_t)size) != 0)) {
        if (fd >= 0) close(fd);
        zwp_linux_dmabuf_feedback_v1_send_done(res);
        return;
    }
    uint8_t *map = size > 0 ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : NULL;
    if (size > 0 && map == MAP_FAILED) { close(fd); zwp_linux_dmabuf_feedback_v1_send_done(res); return; }
    int n = 0;
    for (int i = 0; i < h->dmabuf_format_count; i++) {
        for (int m = 0; m < h->dmabuf_mod_counts[i]; m++) {
            uint8_t *e = map + (size_t)n * 16u;
            dmabuf_encode_format_entry(e, h->dmabuf_formats[i], h->dmabuf_mods[i][m]);
            n++;
        }
    }
    if (map != NULL) munmap(map, size);

    zwp_linux_dmabuf_feedback_v1_send_format_table(res, fd, (uint32_t)size);
    close(fd);

    dmabuf_feedback_send_device(res, main_dev, 0);

    /* Render/transfer tranche: every importable format/modifier pair, on the
     * main device with flags 0 (the protocol has no separate transfer flag;
     * flags 0 means the compositor imports/renders, not direct scanout).
     * Nested/headless hosts have no KMS scanout device and emit only this
     * tranche. A scanout device (future DRM hardware wiring / native test)
     * adds a higher-preference SCANOUT tranche with the 32-bit packed RGB
     * subset first; the table still carries every entry once. */
    uint16_t *all_indices = entries > 0 ? calloc((size_t)entries, sizeof *all_indices) : NULL;
    uint16_t *scanout_indices = entries > 0 ? calloc((size_t)entries, sizeof *scanout_indices) : NULL;
    int scanout_count = 0;
    int idx = 0;
    for (int i = 0; i < h->dmabuf_format_count; i++) {
        for (int m = 0; m < h->dmabuf_mod_counts[i]; m++) {
            if (all_indices != NULL) all_indices[idx] = (uint16_t)idx;
            if (scanout_indices != NULL && fourcc_rgb_bpp(h->dmabuf_formats[i]) == 4) {
                scanout_indices[scanout_count++] = (uint16_t)idx;
            }
            idx++;
        }
    }
    if (all_indices != NULL && h->dmabuf_scanout_device != 0 && scanout_count > 0) {
        dmabuf_feedback_send_tranche(res, h->dmabuf_scanout_device,
            ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT,
            scanout_indices, scanout_count);
    }
    if (all_indices != NULL) {
        dmabuf_feedback_send_tranche(res, main_dev, 0, all_indices, entries);
    } else {
        dmabuf_feedback_send_tranche(res, main_dev, 0, NULL, 0);
    }
    free(all_indices);
    free(scanout_indices);
    zwp_linux_dmabuf_feedback_v1_send_done(res);
}

static void dmabuf_get_feedback_common(struct wl_client *client, struct wl_resource *res,
                                       uint32_t id, WmwlHost *h) {
    struct wl_resource *r = wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &feedback_impl, NULL, NULL);
    feedback_send(h, r);
}

/* ------------------------------------------------------------------------- */
/* Buffer params                                                              */
/* ------------------------------------------------------------------------- */

typedef struct WmwlDmabufParams {
    struct wl_resource *resource;
    int consumed;
    int nplanes;
    int fds[4];
    uint32_t offsets[4];
    uint32_t strides[4];
    uint64_t modifiers[4];
    uint32_t format;             /* set by create*, defaults for checks */
} WmwlDmabufParams;

static void params_cleanup(WmwlDmabufParams *p) {
    for (int i = 0; i < p->nplanes; i++) {
        if (p->fds[i] >= 0) close(p->fds[i]);
        p->fds[i] = -1;
    }
}

static void params_resource_destroy(struct wl_resource *res) {
    WmwlDmabufParams *p = wl_resource_get_user_data(res);
    if (p == NULL) return;
    params_cleanup(p);
    free(p);
}

static void params_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void params_add(struct wl_client *client, struct wl_resource *res, int32_t fd,
                       uint32_t plane_idx, uint32_t offset, uint32_t stride,
                       uint32_t modifier_hi, uint32_t modifier_lo) {
    (void)client;
    WmwlDmabufParams *p = wl_resource_get_user_data(res);
    if (p == NULL || p->consumed) { close(fd); return; }
    if (plane_idx >= 4) {
        close(fd);
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                               "plane index %u too large", plane_idx);
        return;
    }
    if (plane_idx < (uint32_t)p->nplanes && p->fds[plane_idx] >= 0) {
        close(fd);
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
                               "plane %u already set", plane_idx);
        return;
    }
    p->fds[plane_idx] = fd;
    p->offsets[plane_idx] = offset;
    p->strides[plane_idx] = stride;
    p->modifiers[plane_idx] = ((uint64_t)modifier_hi << 32) | modifier_lo;
    if ((int)plane_idx + 1 > p->nplanes) p->nplanes = (int)plane_idx + 1;
}

/* Shared create/create_immed body. `immediate` means the client passed the
 * wl_buffer id itself and no created event is sent on success. */
static void params_create(WmwlHost *h, struct wl_client *client, struct wl_resource *res,
                          int32_t width, int32_t height, uint32_t format, uint32_t flags,
                          uint32_t buffer_id, int immediate) {
    WmwlDmabufParams *p = wl_resource_get_user_data(res);
    if (p == NULL) return;
    if (p->consumed) {
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                               "params already used");
        return;
    }
    if (width <= 0 || height <= 0
        || width > WM_MAX_BUFFER_DIM || height > WM_MAX_BUFFER_DIM
        || (int64_t)width * (int64_t)height > WM_MAX_BUFFER_PIXELS) {
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS,
                               "invalid dimensions %dx%d", width, height);
        return;
    }
    if (p->nplanes == 0) {
        wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                               "no planes added");
        return;
    }
    for (int i = 0; i < p->nplanes; i++) {
        if (p->fds[i] < 0) {
            wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                                   "plane %d has no fd", i);
            return;
        }
    }
    /* The per-plane modifiers from add() are the buffer modifier: they must
     * agree (the v5 rule) and the pair must be advertised. */
    uint64_t modifier = p->modifiers[0];
    for (int i = 1; i < p->nplanes; i++) {
        if (p->modifiers[i] != modifier) {
            wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                                   "planes use different modifiers");
            return;
        }
    }
    (void)flags;
    p->consumed = 1;
    dmabuf_probe(h);
    if (!h->dmabuf_import_ok || !dmabuf_supported(h, format, modifier)) {
        if (immediate) {
            /* No id was consumed: reply with failed and an inert object is
             * not needed (the protocol allows a failed event here too). */
            struct wl_resource *dead = wl_resource_create(client, &wl_buffer_interface, 1, buffer_id);
            if (dead != NULL) wl_resource_set_implementation(dead, &buffer_impl, NULL, NULL);
        }
        zwp_linux_buffer_params_v1_send_failed(res);
        return;
    }
    struct wl_resource *bres = wl_resource_create(client, &wl_buffer_interface, 1,
                                                  immediate ? buffer_id : 0);
    if (bres == NULL) {
        zwp_linux_buffer_params_v1_send_failed(res);
        return;
    }
    WmwlBuffer *b = calloc(1, sizeof *b);
    if (b == NULL) {
        wl_resource_destroy(bres);
        zwp_linux_buffer_params_v1_send_failed(res);
        return;
    }
    b->resource = bres;
    b->kind = WM_BUF_DMABUF;
    b->w = width;
    b->h = height;
    b->format = format;
    b->modifier = modifier;
    b->nplanes = p->nplanes;
    b->egl_image = EGL_NO_IMAGE_KHR;
    for (int i = 0; i < p->nplanes; i++) {
        b->plane_fd[i] = p->fds[i];
        b->plane_offset[i] = p->offsets[i];
        b->plane_stride[i] = p->strides[i];
        p->fds[i] = -1;
    }
    p->nplanes = 0;
    wl_list_insert(&h->buffers, &b->link);
    wl_resource_set_implementation(bres, &buffer_impl, b, buffer_resource_destroy);
    if (!immediate) zwp_linux_buffer_params_v1_send_created(res, bres);
}

static void params_create_req(struct wl_client *client, struct wl_resource *res,
                              int32_t width, int32_t height, uint32_t format, uint32_t flags) {
    params_create(&g_host, client, res, width, height, format, flags, 0, 0);
}

static void params_create_immediate(struct wl_client *client, struct wl_resource *res,
                                    uint32_t buffer_id, int32_t width, int32_t height,
                                    uint32_t format, uint32_t flags) {
    params_create(&g_host, client, res, width, height, format, flags, buffer_id, 1);
}

static const struct zwp_linux_buffer_params_v1_interface params_impl = {
    .destroy = params_destroy_req,
    .add = params_add,
    .create = params_create_req,
    .create_immed = params_create_immediate,
};

/* ------------------------------------------------------------------------- */
/* linux-dmabuf manager                                                       */
/* ------------------------------------------------------------------------- */

static void dmabuf_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void dmabuf_create_params(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *r = wl_resource_create(client, &zwp_linux_buffer_params_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlDmabufParams *p = calloc(1, sizeof *p);
    if (p == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    for (int i = 0; i < 4; i++) p->fds[i] = -1;
    p->resource = r;
    wl_resource_set_implementation(r, &params_impl, p, params_resource_destroy);
}

static void dmabuf_get_default_feedback(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    dmabuf_get_feedback_common(client, res, id, wl_resource_get_user_data(res));
}

static void dmabuf_get_surface_feedback(struct wl_client *client, struct wl_resource *res,
                                        uint32_t id, struct wl_resource *surface) {
    (void)surface;
    dmabuf_get_feedback_common(client, res, id, wl_resource_get_user_data(res));
}

static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {
    .destroy = dmabuf_destroy_req,
    .create_params = dmabuf_create_params,
    .get_default_feedback = dmabuf_get_default_feedback,
    .get_surface_feedback = dmabuf_get_surface_feedback,
};

void dmabuf_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    WmwlHost *h = data;
    dmabuf_probe(h);
    struct wl_resource *res = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &dmabuf_impl, h, NULL);
    /* v1/v2: format only. v3: format + modifier. v4: the feedback object
     * carries the format table instead. */
    if (version < 4) {
        for (int i = 0; i < h->dmabuf_format_count; i++) {
            zwp_linux_dmabuf_v1_send_format(res, h->dmabuf_formats[i]);
            if (version >= 3) {
                for (int m = 0; m < h->dmabuf_mod_counts[i]; m++) {
                    uint64_t mod = h->dmabuf_mods[i][m];
                    zwp_linux_dmabuf_v1_send_modifier(res, h->dmabuf_formats[i],
                                                     (uint32_t)(mod >> 32), (uint32_t)mod);
                }
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Buffer plumbing (called from wayland_render.c / wayland_surface.c)         */
/* ------------------------------------------------------------------------- */

/* Plane 3 was added by the modifiers extension in a separate token range. */
static EGLint dmabuf_plane_fd_attr(int plane) {
    static const EGLint fd[] = { EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
                                 EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT };
    return fd[plane];
}

GLuint dmabuf_texture(WmwlBuffer *b) {
    WmwlHost *h = &g_host;
    if (b->tex_valid) return b->tex;
    if (b->w <= 0 || b->h <= 0 || b->w > WM_MAX_BUFFER_DIM || b->h > WM_MAX_BUFFER_DIM
        || (int64_t)b->w * (int64_t)b->h > WM_MAX_BUFFER_PIXELS) return 0;
    if (h->egl_display == EGL_NO_DISPLAY || !h->gl_ready) return 0;
    if (p_eglCreateImage == NULL) p_eglCreateImage = (PFNEGLCREATEIMAGEKHRPROC)egl_proc("eglCreateImageKHR");
    if (p_eglDestroyImage == NULL) p_eglDestroyImage = (PFNEGLDESTROYIMAGEKHRPROC)egl_proc("eglDestroyImageKHR");
    if (p_glEGLImageTargetTexture == NULL) p_glEGLImageTargetTexture = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)egl_proc("glEGLImageTargetTexture2DOES");
    if (p_eglCreateImage == NULL || p_glEGLImageTargetTexture == NULL) return 0;
    if (b->egl_image == EGL_NO_IMAGE_KHR) {
        EGLint attrs[64];
        int n = 0;
        attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
        attrs[n++] = (EGLint)b->format;
        attrs[n++] = EGL_WIDTH;
        attrs[n++] = b->w;
        attrs[n++] = EGL_HEIGHT;
        attrs[n++] = b->h;
        for (int i = 0; i < b->nplanes && i < 4; i++) {
            EGLint base = dmabuf_plane_fd_attr(i);
            attrs[n++] = base;
            attrs[n++] = b->plane_fd[i];
            attrs[n++] = base + 1; /* OFFSET */
            attrs[n++] = (EGLint)b->plane_offset[i];
            attrs[n++] = base + 2; /* PITCH */
            attrs[n++] = (EGLint)b->plane_stride[i];
            if (h->dmabuf_modifiers_ok && b->modifier != DRM_FORMAT_MOD_INVALID) {
                attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT + i * 2;
                attrs[n++] = (EGLint)(b->modifier & 0xFFFFFFFFu);
                attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT + i * 2;
                attrs[n++] = (EGLint)(b->modifier >> 32);
            }
        }
        attrs[n++] = EGL_NONE;
        b->egl_image = p_eglCreateImage(h->egl_display, EGL_NO_CONTEXT,
                                       EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
        if (b->egl_image == EGL_NO_IMAGE_KHR) {
            NESTED_DEBUG("dmabuf eglCreateImage failed fmt=%08x mod=%llx err=%x\n",
                         b->format, (unsigned long long)b->modifier, eglGetError());
            return 0;
        }
    }
    if (b->tex == 0) glGenTextures(1, &b->tex);
    glBindTexture(GL_TEXTURE_2D, b->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glEGLImageTargetTexture(GL_TEXTURE_2D, b->egl_image);
    b->tex_valid = 1;
    return b->tex;
}

void dmabuf_buffer_cleanup(WmwlBuffer *b) {
    if (b->kind != WM_BUF_DMABUF) return;
    if (b->egl_image != EGL_NO_IMAGE_KHR) {
        if (p_eglDestroyImage == NULL) p_eglDestroyImage = (PFNEGLDESTROYIMAGEKHRPROC)egl_proc("eglDestroyImageKHR");
        /* After wmwl_close the display is gone; the image dies with it. */
        if (p_eglDestroyImage != NULL && g_host.egl_display != EGL_NO_DISPLAY) {
            p_eglDestroyImage(g_host.egl_display, b->egl_image);
        }
        b->egl_image = EGL_NO_IMAGE_KHR;
    }
    for (int i = 0; i < b->nplanes; i++) {
        if (b->plane_fd[i] >= 0) close(b->plane_fd[i]);
        b->plane_fd[i] = -1;
    }
}

/* ------------------------------------------------------------------------- */
/* Explicit synchronization                                                   */
/* ------------------------------------------------------------------------- */

typedef struct WmwlSyncTimeline {
    int fd;
} WmwlSyncTimeline;

/* Import a client timeline fd into a handle of our DRM file and close the fd:
 * handles stay valid for the wait/signal, fds do not survive event-loop
 * dispatch (the test harness reuses low fd numbers). */
static int sync_import_fd(int fd) {
    if (fd < 0 || g_host.drm_fd < 0) { if (fd >= 0) close(fd); return -1; }
    uint32_t handle = 0;
    int rc = drmSyncobjFDToHandle(g_host.drm_fd, fd, &handle);
    close(fd);
    return rc == 0 ? (int)handle : -1;
}

static void sync_handle_drop(WmwlHost *h, int handle) {
    if (handle < 0 || h->drm_fd < 0) return;
    drmSyncobjDestroy(h->drm_fd, (uint32_t)handle);
}

static int sync_point_ready(WmwlHost *h, int handle, uint64_t point) {
    if (handle < 0) return 1;
    if (h->drm_fd < 0) return 1; /* no render node: cannot wait, do not stall */
    uint32_t hd = (uint32_t)handle;
    int rc = drmSyncobjTimelineWait(h->drm_fd, &hd, &point, 1, 0,
                                   DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL);
    return rc == 0;
}

static void sync_signal(WmwlHost *h, int handle, uint64_t point) {
    if (handle < 0 || h->drm_fd < 0) return;
    uint32_t hd = (uint32_t)handle;
    drmSyncobjTimelineSignal(h->drm_fd, &hd, &point, 1);
}

int sync_surface_ready(WmwlSurface *s) {
    return !s->acquire_set || !s->acquire_blocked;
}

/* Signal a release point: the client's release timeline must advance whenever
 * the compositor is done with the buffer - a newer commit superseded it or the
 * surface is going away - or the client can wait forever before reusing it. */
static void sync_release_signal(WmwlHost *h, int handle, uint64_t point) {
    NESTED_DEBUG("sync release signal handle=%d point=%llu\n", handle, (unsigned long long)point);
    sync_signal(h, handle, point);
}

/* Move the pending acquire/release points onto the current buffer. */
static void sync_apply_pending(WmwlSurface *s) {
    if (s->pending_acquire_set) {
        s->acquire_handle = s->pending_acquire_handle;
        s->acquire_point = s->pending_acquire_point;
        s->acquire_set = 1;
        s->acquire_blocked = 1;
        s->pending_acquire_handle = -1;
        s->pending_acquire_set = 0;
    }
    if (s->pending_release_set) {
        s->release_handle = s->pending_release_handle;
        s->release_point = s->pending_release_point;
        s->release_set = 1;
        s->pending_release_handle = -1;
        s->pending_release_set = 0;
    }
}

/* The kernel does not allow syncobj fds in epoll (EPERM), so readiness is
 * checked once per event-loop iteration instead (sync_pump from host_flush): the
 * wait is a zero-timeout ioctl, and a ready acquire point marks the frame
 * dirty so the next flush presents it. */
void sync_pump(WmwlHost *h) {
    WmwlSurface *s;
    wl_list_for_each(s, &h->surfaces, link) {
        /* A held commit keeps its points pending with the buffer (the switch
         * happens later in surface_ext_presented): apply them once it is
         * current, never to the buffer that is still on screen. */
        if (!s->attach_pending && s->pending_buffer == NULL &&
            (s->pending_acquire_set || s->pending_release_set)) {
            sync_apply_pending(s);
        }
        /* A fence that signals during submission belongs to the next
         * frame. Drawing, feedback and release must see the same answer. */
        if (s->acquire_set) {
            s->acquire_blocked = !sync_point_ready(h, s->acquire_handle, s->acquire_point);
            if (!s->acquire_blocked) mark_dirty(h);
        }
    }
}

/* Surface destroy: consume every sync point. Committed and pending release
 * points are signalled (the buffers will not be read again), acquire handles
 * are dropped, and the syncobj surface object is made inert so it cannot
 * dereference the freed surface. */
void sync_surface_reset(WmwlSurface *s) {
    if (s->acquire_source != NULL) {
        wl_event_source_remove(s->acquire_source);
        s->acquire_source = NULL;
    }
    if (s->release_set) sync_release_signal(s->host, s->release_handle, s->release_point);
    if (s->pending_release_set) sync_release_signal(s->host, s->pending_release_handle, s->pending_release_point);
    sync_handle_drop(s->host, s->acquire_handle);
    sync_handle_drop(s->host, s->release_handle);
    sync_handle_drop(s->host, s->pending_acquire_handle);
    sync_handle_drop(s->host, s->pending_release_handle);
    s->acquire_handle = -1;
    s->release_handle = -1;
    s->pending_acquire_handle = -1;
    s->pending_release_handle = -1;
    s->acquire_set = 0;
    s->release_set = 0;
    s->pending_acquire_set = 0;
    s->pending_release_set = 0;
    if (s->syncobj_res != NULL) {
        struct wl_resource *r = s->syncobj_res;
        s->syncobj_res = NULL;
        wl_resource_set_user_data(r, NULL);
    }
}

void sync_surface_commit(WmwlSurface *s) {
    if (s->syncobj_res == NULL) {
        s->attach_pending = 0;
        return;
    }
    WmwlBuffer *committed = s->pending_detach ? NULL :
        (s->pending_buffer ? s->pending_buffer : s->buffer);
    if (s->attach_pending && !s->pending_acquire_set && committed != NULL) {
        wl_resource_post_error(s->syncobj_res,
                               WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_ACQUIRE_POINT,
                               "buffer committed without acquire point");
    }
    if (s->pending_acquire_set && committed == NULL) {
        wl_resource_post_error(s->syncobj_res,
                               WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_BUFFER,
                               "acquire point without buffer");
    }
    if (!s->attach_pending) return;
    if (s->pending_buffer != NULL) {
        /* fifo/commit-timing holds this buffer: its points belong to it and
         * are applied by sync_pump once the buffer becomes current. Applying
         * them now would gate the old buffer on the new buffer's timeline. */
        s->attach_pending = 0;
        return;
    }
    /* This commit supersedes the previous points: signal the old release
     * point before dropping the handle (the old buffer will not be drawn). */
    if (s->release_set) sync_release_signal(s->host, s->release_handle, s->release_point);
    if (s->acquire_source != NULL) {
        wl_event_source_remove(s->acquire_source);
        s->acquire_source = NULL;
    }
    sync_handle_drop(s->host, s->acquire_handle);
    sync_handle_drop(s->host, s->release_handle);
    s->acquire_handle = -1;
    s->release_handle = -1;
    s->acquire_set = 0;
    s->release_set = 0;
    sync_apply_pending(s);
    s->attach_pending = 0;
}

void sync_surface_presented(WmwlSurface *s) {
    if (!s->acquire_set) return;
    if (!sync_surface_ready(s)) return;
    if (s->release_set) sync_release_signal(s->host, s->release_handle, s->release_point);
    if (s->acquire_source != NULL) {
        wl_event_source_remove(s->acquire_source);
        s->acquire_source = NULL;
    }
    sync_handle_drop(s->host, s->acquire_handle);
    sync_handle_drop(s->host, s->release_handle);
    s->acquire_handle = -1;
    s->release_handle = -1;
    s->acquire_set = 0;
    s->release_set = 0;
}

/* --- syncobj resources --- */

static void timeline_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void timeline_resource_destroy(struct wl_resource *res) {
    WmwlSyncTimeline *t = wl_resource_get_user_data(res);
    if (t == NULL) return;
    if (t->fd >= 0) close(t->fd);
    free(t);
}

static const struct wp_linux_drm_syncobj_timeline_v1_interface timeline_impl = {
    .destroy = timeline_destroy_req,
};

static void syncobj_import_timeline(struct wl_client *client, struct wl_resource *res,
                                    uint32_t id, int32_t fd) {
    struct wl_resource *r = wl_resource_create(client, &wp_linux_drm_syncobj_timeline_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { close(fd); wl_client_post_no_memory(client); return; }
    WmwlSyncTimeline *t = calloc(1, sizeof *t);
    if (t == NULL) { close(fd); wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    t->fd = fd;
    wl_resource_set_implementation(r, &timeline_impl, t, timeline_resource_destroy);
}

static void syncobj_surface_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void syncobj_surface_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    if (s->syncobj_res == res) s->syncobj_res = NULL;
    /* Committed points keep working (the protocol says they are not unset),
     * but points staged since the last commit are discarded: signal the
     * pending release so a client waiting on it cannot stall. */
    if (s->pending_release_set) sync_release_signal(s->host, s->pending_release_handle, s->pending_release_point);
    sync_handle_drop(s->host, s->pending_acquire_handle);
    sync_handle_drop(s->host, s->pending_release_handle);
    s->pending_acquire_handle = -1;
    s->pending_release_handle = -1;
    s->pending_acquire_set = 0;
    s->pending_release_set = 0;
}

static void syncobj_set_point(struct wl_resource *res, struct wl_resource *timeline,
                              uint32_t hi, uint32_t lo, int acquire) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    if (s == NULL) return;
    WmwlSyncTimeline *t = timeline != NULL ? wl_resource_get_user_data(timeline) : NULL;
    int fd = t != NULL && t->fd >= 0 ? fcntl(t->fd, F_DUPFD_CLOEXEC, 0) : -1;
    int handle = sync_import_fd(fd);
    uint64_t point = ((uint64_t)hi << 32) | lo;
    if (acquire) {
        sync_handle_drop(s->host, s->pending_acquire_handle);
        s->pending_acquire_handle = handle;
        s->pending_acquire_point = point;
        s->pending_acquire_set = 1;
    } else {
        sync_handle_drop(s->host, s->pending_release_handle);
        s->pending_release_handle = handle;
        s->pending_release_point = point;
        s->pending_release_set = 1;
    }
}

static void syncobj_set_acquire(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *timeline, uint32_t hi, uint32_t lo) {
    (void)client;
    syncobj_set_point(res, timeline, hi, lo, 1);
}

static void syncobj_set_release(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *timeline, uint32_t hi, uint32_t lo) {
    (void)client;
    syncobj_set_point(res, timeline, hi, lo, 0);
}

static const struct wp_linux_drm_syncobj_surface_v1_interface syncobj_surface_impl = {
    .destroy = syncobj_surface_destroy_req,
    .set_acquire_point = syncobj_set_acquire,
    .set_release_point = syncobj_set_release,
};

static void syncobj_get_surface(struct wl_client *client, struct wl_resource *res,
                                uint32_t id, struct wl_resource *surface) {
    WmwlSurface *s = wl_resource_get_user_data(surface);
    if (s != NULL && s->syncobj_res != NULL) {
        wl_resource_post_error(res, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_SURFACE_EXISTS,
                               "surface already has a syncobj object");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &wp_linux_drm_syncobj_surface_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    if (s != NULL) s->syncobj_res = r;
    wl_resource_set_implementation(r, &syncobj_surface_impl, s, syncobj_surface_resource_destroy);
}

static void syncobj_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wp_linux_drm_syncobj_manager_v1_interface syncobj_manager_impl = {
    .destroy = syncobj_manager_destroy_req,
    .get_surface = syncobj_get_surface,
    .import_timeline = syncobj_import_timeline,
};

void syncobj_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wp_linux_drm_syncobj_manager_v1_interface,
                                                version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &syncobj_manager_impl, NULL, NULL);
}

/* ------------------------------------------------------------------------- */
/* Mesa wl_drm (legacy EGL/DRM prime buffer factory)                          */
/* ------------------------------------------------------------------------- */
/*
 * Client-visible stub matching wlroots' wl_drm: advertises the DRM device
 * node, the importable DRM fourcc formats and PRIME capability, answers
 * authenticate with authenticated, and wraps create_prime_buffer fds in the
 * same WmwlBuffer/dma-buf import path as linux-dmabuf. Flink names are not
 * supported (handled with a protocol error). The global is only created when
 * the host actually opened a DRM node (or through the native test enabling
 * hook): on a headless/software host without an accessible DRM device, the
 * linux-dmabuf v4 feedback / v3 format list remains the advertised path.
 */
static void wl_drm_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void wl_drm_authenticate(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    (void)client; (void)id;
    wl_drm_send_authenticated(res);
}

static void wl_drm_create_buffer(struct wl_client *client, struct wl_resource *res,
                                 uint32_t id, uint32_t name, int32_t width, int32_t height,
                                 uint32_t stride, uint32_t format) {
    (void)client; (void)id; (void)name; (void)width; (void)height; (void)stride; (void)format;
    wl_resource_post_error(res, 0, "wl_drm flink handles are not supported");
}

static void wl_drm_create_planar_buffer(struct wl_client *client, struct wl_resource *res,
                                        uint32_t id, uint32_t name, int32_t width,
                                        int32_t height, uint32_t format, int32_t offset0,
                                        int32_t stride0, int32_t offset1, int32_t stride1,
                                        int32_t offset2, int32_t stride2) {
    (void)client; (void)id; (void)name; (void)width; (void)height; (void)format;
    (void)offset0; (void)stride0; (void)offset1; (void)stride1; (void)offset2; (void)stride2;
    wl_resource_post_error(res, 0, "wl_drm flink handles are not supported");
}

static void wl_drm_create_prime_buffer(struct wl_client *client, struct wl_resource *res,
                                       uint32_t id, int32_t fd, int32_t width, int32_t height,
                                       uint32_t format, int32_t offset0, int32_t stride0,
                                       int32_t offset1, int32_t stride1, int32_t offset2,
                                       int32_t stride2) {
    WmwlHost *h = wl_resource_get_user_data(res);
    if (h == NULL || fd < 0) {
        if (fd >= 0) close(fd);
        wl_resource_post_error(res, 0, "wl_drm invalid prime buffer");
        return;
    }
    /* Mesa wl_drm v2 carries no modifier. Let EGL infer the layout from
     * the fd. Explicit modifier validation belongs to linux-dmabuf. */
    int known = dmabuf_format_supported(h, format);
    int width_ok = width > 0 && height > 0
        && width <= WM_MAX_BUFFER_DIM && height <= WM_MAX_BUFFER_DIM
        && (int64_t)width * (int64_t)height <= WM_MAX_BUFFER_PIXELS;
    if (!width_ok || !h->dmabuf_import_ok || !known || offset0 < 0 || stride0 <= 0 ||
        stride1 < 0 || stride2 < 0 || (stride1 && offset1 < 0) ||
        (stride2 && (!stride1 || offset2 < 0))) {
        close(fd);
        struct wl_resource *dead = wl_resource_create(client, &wl_buffer_interface, 1, id);
        if (dead != NULL) wl_resource_set_implementation(dead, &buffer_impl, NULL, NULL);
        return;
    }
    int nplanes = 1;
    if (stride1 > 0 && offset1 >= 0) nplanes = 2;
    if (stride2 > 0 && offset2 >= 0) nplanes = 3;
    struct wl_resource *bres = wl_resource_create(client, &wl_buffer_interface, 1, id);
    if (bres == NULL) { close(fd); wl_client_post_no_memory(client); return; }
    WmwlBuffer *b = calloc(1, sizeof *b);
    if (b == NULL) { wl_resource_destroy(bres); close(fd); wl_client_post_no_memory(client); return; }
    for (int i = 0; i < 4; i++) b->plane_fd[i] = -1;
    b->resource = bres;
    b->kind = WM_BUF_DMABUF;
    b->w = width;
    b->h = height;
    b->format = format;
    b->modifier = DRM_FORMAT_MOD_INVALID;
    b->nplanes = nplanes;
    b->egl_image = EGL_NO_IMAGE_KHR;
    for (int i = 0; i < nplanes; i++) {
        int pfd = i == 0 ? fd : dup(fd);
        if (pfd < 0) {
            for (int j = 0; j < i; j++) if (b->plane_fd[j] >= 0) close(b->plane_fd[j]);
            if (nplanes == 1 && b->plane_fd[0] < 0) close(fd);
            free(b);
            wl_resource_destroy(bres);
            wl_resource_post_error(res, 0, "wl_drm cannot duplicate prime fd");
            return;
        }
        b->plane_fd[i] = pfd;
        if (i == 0) { b->plane_offset[i] = (uint32_t)offset0; b->plane_stride[i] = (uint32_t)stride0; }
        else if (i == 1) { b->plane_offset[i] = (uint32_t)offset1; b->plane_stride[i] = (uint32_t)stride1; }
        else { b->plane_offset[i] = (uint32_t)offset2; b->plane_stride[i] = (uint32_t)stride2; }
    }
    wl_list_insert(&h->buffers, &b->link);
    wl_resource_set_implementation(bres, &buffer_impl, b, buffer_resource_destroy);
}

static const struct wl_drm_interface wl_drm_impl = {
    .authenticate = wl_drm_authenticate,
    .create_buffer = wl_drm_create_buffer,
    .create_planar_buffer = wl_drm_create_planar_buffer,
    .create_prime_buffer = wl_drm_create_prime_buffer,
};

void wl_drm_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    WmwlHost *h = data;
    if (h == NULL) return;
    dmabuf_probe(h);
    struct wl_resource *res = wl_resource_create(client, &wl_drm_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &wl_drm_impl, h, NULL);
    const char *name = h->wl_drm_device[0] != 0 ? h->wl_drm_device : "drm-test";
    wl_drm_send_device(res, name);
    uint32_t last_format = 0;
    int have_last = 0;
    for (int i = 0; i < h->dmabuf_format_count; i++) {
        if (have_last && h->dmabuf_formats[i] == last_format) continue;
        wl_drm_send_format(res, h->dmabuf_formats[i]);
        last_format = h->dmabuf_formats[i];
        have_last = 1;
    }
    if (version >= 2 && h->dmabuf_import_ok && h->dmabuf_format_count > 0) {
        wl_drm_send_capabilities(res, 1u /* prime */);
    }
}

void wl_drm_register_with_device(WmwlHost *h, const char *device) {
    if (h == NULL || h->display == NULL) return;
    if (device != NULL && device[0] != 0) {
        snprintf(h->wl_drm_device, sizeof h->wl_drm_device, "%s", device);
    } else if (h->wl_drm_device[0] == 0) {
        snprintf(h->wl_drm_device, sizeof h->wl_drm_device, "%s", "drm-test");
    }
    if (h->wl_drm_global == NULL) {
        h->wl_drm_global = wl_global_create(h->display, &wl_drm_interface, 2, h, wl_drm_bind);
    }
}

static int dmabuf_open_validated_drm_node(const char *path, char *out_path, size_t out_cap) {
    if (path == NULL || path[0] == 0) return -1;
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;
    drmVersionPtr ver = drmGetVersion(fd);
    if (ver == NULL) {
        close(fd);
        return -1;
    }
    drmFreeVersion(ver);
    if (out_path != NULL && out_cap > 0) snprintf(out_path, out_cap, "%s", path);
    return fd;
}

/* The Blood plan returns the linux-dmabuf version in the low byte and
 * the optional wl_drm and timeline globals in the next two bits. */
extern uint32_t wmwl_dmabuf_plan(uint32_t formats, uint64_t renderer, uint64_t opened, uint32_t timeline);
enum { DMABUF_VERSION_MASK = 255, DMABUF_LEGACY = 256, DMABUF_TIMELINE = 512 };

static void dmabuf_publish_globals(WmwlHost *h, uint32_t plan) {
    uint32_t version = plan & DMABUF_VERSION_MASK;
    if (!version) return;
    h->dmabuf_global = wl_global_create(h->display, &zwp_linux_dmabuf_v1_interface, version, h, dmabuf_bind);
    if (plan & DMABUF_TIMELINE)
        h->syncobj_global = wl_global_create(h->display, &wp_linux_drm_syncobj_manager_v1_interface, 1, h, syncobj_bind);
    if (plan & DMABUF_LEGACY) wl_drm_register_with_device(h, h->drm_node_path);
}

/* Headless protocol fixtures can seed formats after creating the socket.
 * Both desktop backends instead register after EGL initialization below. */
void dmabuf_register(WmwlHost *h) {
    syncobj_init(h);
    h->dmabuf_main_device = dmabuf_node_device(h);
    uint32_t version = h->dmabuf_main_device ? 4u : 3u;
    dmabuf_publish_globals(h, version | DMABUF_TIMELINE);
}

/* Resolve a primary or render device to the render node of that same GPU.
 * Never open a primary node to do this. An override may name a symlink,
 * but cannot redirect legacy clients or timeline waits to a different GPU. */
static dev_t dmabuf_open_renderer(WmwlHost *h, dev_t device) {
    drmDevicePtr gpu = NULL;
    const char *override = getenv("INSTANTWM_DRM_NODE");
    const char *path = override;
    if (device) {
        if (drmGetDeviceFromDevId(device, 0, &gpu) != 0 || !gpu) return 0;
        if (!(gpu->available_nodes & (1 << DRM_NODE_RENDER))) {
            drmFreeDevice(&gpu);
            return 0;
        }
        path = gpu->nodes[DRM_NODE_RENDER];
    }
    dev_t renderer = dmabuf_drm_node(path);
    if (renderer && override && *override && dmabuf_drm_node(override) == renderer)
        path = override;
    int fd = renderer ? dmabuf_open_validated_drm_node(path, h->drm_node_path,
                                                       sizeof h->drm_node_path) : -1;
    if (gpu) drmFreeDevice(&gpu);
    if (fd < 0) return renderer;
    struct stat st;
    if (drmGetNodeTypeFromFd(fd) != DRM_NODE_RENDER || fstat(fd, &st) != 0) {
        close(fd);
        h->drm_node_path[0] = 0;
        return renderer;
    }
    h->drm_fd = fd;
    h->dmabuf_main_device = st.st_rdev;
    return renderer;
}

/* Probe once after EGL initialization. Nested displays have no KMS card.
 * Importable modifiers alone do not prove direct scanout capability. */
void dmabuf_register_for_card(WmwlHost *h, int card_fd, const char *card_path) {
    dmabuf_probe(h);
    dev_t device = dmabuf_egl_device(h);
    struct stat card;
    if (!device && card_fd >= 0 && fstat(card_fd, &card) == 0 && S_ISCHR(card.st_mode))
        device = card.st_rdev;
    dev_t renderer = h->dmabuf_format_count ? dmabuf_open_renderer(h, device) : 0;
    uint64_t timeline = 0;
    int sync = h->drm_fd >= 0 && drmGetCap(h->drm_fd, DRM_CAP_SYNCOBJ_TIMELINE, &timeline) == 0 && timeline;
    uint32_t plan = wmwl_dmabuf_plan(h->dmabuf_format_count, renderer, h->dmabuf_main_device, sync);
    if (!(plan & DMABUF_LEGACY)) {
        syncobj_teardown(h);
        h->drm_node_path[0] = 0;
        h->dmabuf_main_device = 0;
        if (card_path) fprintf(stderr, "instantwm: no usable render node for %s; omitting wl_drm\n", card_path);
    }
    dmabuf_publish_globals(h, plan);
}

/* Open the render node once for syncobj waits/signals. -1 when none exists
 * (explicit sync then degrades to "always ready", documented). Reject
 * non-DRM nodes (for example $INSTANTWM_DRM_NODE pointing at a regular file):
 * libdrm's version ioctl is the validity check. */
void syncobj_init(WmwlHost *h) {
    h->drm_fd = -1;
    h->drm_node_path[0] = 0;
    const char *path = getenv("INSTANTWM_DRM_NODE");
    if (path == NULL || path[0] == 0) path = "/dev/dri/renderD128";
    int fd = dmabuf_open_validated_drm_node(path, h->drm_node_path, sizeof h->drm_node_path);
    if (fd >= 0 && drmGetNodeTypeFromFd(fd) != DRM_NODE_RENDER) {
        close(fd);
        h->drm_node_path[0] = 0;
        fd = -1;
    }
    h->drm_fd = fd;
}

void syncobj_teardown(WmwlHost *h) {
    if (h->drm_fd >= 0) close(h->drm_fd);
    h->drm_fd = -1;
}

/* ------------------------------------------------------------------------- */
/* Import checks (native tests)                                               */
/* ------------------------------------------------------------------------- */

/* Bytes per pixel for single-plane packed RGB formats a memfd can back;
 * 0 for everything else (multi-plane or unknown). */
static int fourcc_rgb_bpp(uint32_t format) {
    switch (format) {
    case DRM_FORMAT_ARGB8888: case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_ABGR8888: case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_RGBA8888: case DRM_FORMAT_RGBX8888:
    case DRM_FORMAT_BGRA8888: case DRM_FORMAT_BGRX8888:
        return 4;
    case DRM_FORMAT_RGB565: case DRM_FORMAT_BGR565:
        return 2;
    default:
        return 0;
    }
}

/* Whether eglCreateImageKHR accepts (format, modifier) at all, using a
 * scratch memfd. A memfd is not a real dma-buf, so pure software EGL stacks
 * refuse it (EGL_BAD_ALLOC); the tests treat that as "cannot check here". */
int dmabuf_can_import(WmwlHost *h, uint32_t format, uint64_t modifier) {
    if (h == NULL || h->egl_display == EGL_NO_DISPLAY || !h->gl_ready) return 0;
    if (p_eglCreateImage == NULL) p_eglCreateImage = (PFNEGLCREATEIMAGEKHRPROC)egl_proc("eglCreateImageKHR");
    if (p_eglDestroyImage == NULL) p_eglDestroyImage = (PFNEGLDESTROYIMAGEKHRPROC)egl_proc("eglDestroyImageKHR");
    if (p_eglCreateImage == NULL) return 0;
    int fd = memfd_create("instantwm-import-probe", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, 64 * 64 * 4) != 0) { close(fd); return 0; }
    EGLint attrs[32];
    int n = 0;
    attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT; attrs[n++] = (EGLint)format;
    attrs[n++] = EGL_WIDTH; attrs[n++] = 64;
    attrs[n++] = EGL_HEIGHT; attrs[n++] = 64;
    attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT; attrs[n++] = fd;
    attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT; attrs[n++] = 0;
    attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT; attrs[n++] = 64 * 4;
    if (h->dmabuf_modifiers_ok && modifier != DRM_FORMAT_MOD_INVALID) {
        attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT; attrs[n++] = (EGLint)(modifier & 0xFFFFFFFFu);
        attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT; attrs[n++] = (EGLint)(modifier >> 32);
    }
    attrs[n++] = EGL_NONE;
    EGLImageKHR img = p_eglCreateImage(h->egl_display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    if (img != EGL_NO_IMAGE_KHR && p_eglDestroyImage != NULL) p_eglDestroyImage(h->egl_display, img);
    close(fd);
    return img != EGL_NO_IMAGE_KHR;
}

/* Every advertised single-plane RGB format/modifier must be importable.
 * -1 when the environment cannot check (nothing advertised, or the EGL stack
 * refuses memfd imports entirely), 0 when some advertised entry failed, 1
 * when all passed. */
int32_t wmwl_test_dmabuf_import(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    dmabuf_probe(h);
    if (h->dmabuf_format_count == 0 || !h->dmabuf_import_ok) return -1;
    int tried = 0, ok = 0;
    for (int i = 0; i < h->dmabuf_format_count; i++) {
        if (fourcc_rgb_bpp(h->dmabuf_formats[i]) == 0) continue;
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
    if (out == NULL || cap < 16u) return 0;
    dmabuf_encode_format_entry(out, format, modifier);
    return 16;
}

int32_t wmwl_test_dmabuf_encode_device(uint64_t device_bits, uint8_t *out, size_t cap) {
    return (int32_t)dmabuf_encode_device(out, cap, (dev_t)device_bits);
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
    if (egl_extension("EGL_EXT_device_drm_render_node", "EGL_EXT_device_drm") ||
        !egl_extension("A EGL_EXT_device_drm B", "EGL_EXT_device_drm") ||
        dmabuf_plane_fd_attr(3) != EGL_DMA_BUF_PLANE3_FD_EXT ||
        dmabuf_plane_fd_attr(3) + 2 != EGL_DMA_BUF_PLANE3_PITCH_EXT) return 0;
    EGLint fmts[40];
    for (int i = 0; i < 38; i++) fmts[i] = DRM_FORMAT_NV12;
    fmts[38] = DRM_FORMAT_XRGB8888;
    fmts[39] = DRM_FORMAT_ARGB8888;
    int order[40];
    int n = dmabuf_select_format_indices(fmts, 40, order, 32);
    if (n != 32) return 0;
    if (fmts[order[0]] != DRM_FORMAT_XRGB8888) return 0;
    if (fmts[order[1]] != DRM_FORMAT_ARGB8888) return 0;

    EGLuint64KHR mods[24];
    EGLBoolean ext[24];
    for (int i = 0; i < 24; i++) {
        mods[i] = (EGLuint64KHR)(0x100u + (unsigned)i);
        ext[i] = i == 0 ? EGL_TRUE : EGL_FALSE;
    }
    mods[23] = DRM_FORMAT_MOD_LINEAR;
    ext[23] = EGL_FALSE;
    uint64_t picked[16];
    int kept = dmabuf_select_modifiers(mods, ext, 24, picked, 16);
    if (kept != 16) return 0;
    if (picked[0] != DRM_FORMAT_MOD_LINEAR) return 0;
    for (int i = 0; i < kept; i++) {
        if (picked[i] == 0x100u) return 0; /* external-only modifier must be skipped */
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
