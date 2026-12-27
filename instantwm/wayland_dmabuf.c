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

/* Policy transitions live in backend/dmabuf_policy.blood (models in
 * backend/dmabuf_policy_tests.blood). This host keeps live resources, fds,
 * syncobj handles, EGL/GL imports/ioctls, memory and wire sends. */
#define DMABUF_PARAM_ACT_ADD_OK 1u
#define DMABUF_PARAM_ACT_ADD_ERR_ALREADY_USED 2u
#define DMABUF_PARAM_ACT_ADD_ERR_PLANE_IDX 3u
#define DMABUF_PARAM_ACT_ADD_ERR_PLANE_SET 4u
#define DMABUF_PARAM_ACT_CREATE_READY 5u
#define DMABUF_PARAM_ACT_CREATE_ERR_ALREADY_USED 6u
#define DMABUF_PARAM_ACT_CREATE_ERR_INVALID_DIMENSIONS 7u
#define DMABUF_PARAM_ACT_CREATE_ERR_INCOMPLETE 8u
#define DMABUF_PARAM_ACT_CREATE_ERR_INVALID_FORMAT 9u
#define DMABUF_PARAM_ACT_CREATED 10u
#define DMABUF_PARAM_ACT_CREATED_IMMEDIATE 11u
#define DMABUF_PARAM_ACT_FAILED 12u
#define DMABUF_PARAM_ACT_FAILED_IMMEDIATE 13u

#define DMABUF_PROBE_ACT_ABORT 0u
#define DMABUF_PROBE_ACT_LEGACY 1u
#define DMABUF_PROBE_ACT_MODIFIERS 2u

#define DMABUF_BIND_ACT_FORMATS 1u
#define DMABUF_BIND_ACT_MODIFIERS 2u

#define DMABUF_FEEDBACK_ACT_DONE 1u
#define DMABUF_FEEDBACK_ACT_FORMAT_TABLE 2u
#define DMABUF_FEEDBACK_ACT_MAIN_DEVICE 4u
#define DMABUF_FEEDBACK_ACT_RENDER_TRANCHE 8u
#define DMABUF_FEEDBACK_ACT_SCANOUT_TRANCHE 16u

#define WL_DRM_BIND_ACT_DEVICE 1u
#define WL_DRM_BIND_ACT_FORMATS 2u
#define WL_DRM_BIND_ACT_CAPABILITIES 4u

#define WL_DRM_PRIME_ACT_ERROR 1u
#define WL_DRM_PRIME_ACT_REJECT 2u
#define WL_DRM_PRIME_ACT_CREATE 3u

#define SYNC_ACT_SIGNAL_RELEASE (1u << 0)
#define SYNC_ACT_SIGNAL_PENDING_RELEASE (1u << 1)
#define SYNC_ACT_DROP_ACQUIRE (1u << 2)
#define SYNC_ACT_DROP_RELEASE (1u << 3)
#define SYNC_ACT_DROP_PENDING_ACQUIRE (1u << 4)
#define SYNC_ACT_DROP_PENDING_RELEASE (1u << 5)
#define SYNC_ACT_REMOVE_SOURCE (1u << 6)
#define SYNC_ACT_CLEAR_ATTACH_PENDING (1u << 7)
#define SYNC_ACT_ERR_NO_ACQUIRE (1u << 8)
#define SYNC_ACT_ERR_NO_BUFFER (1u << 9)
#define SYNC_ACT_ERR_SURFACE_EXISTS (1u << 10)
#define SYNC_ACT_DETACH_RESOURCE (1u << 11)
#define SYNC_ACT_MARK_DIRTY (1u << 12)

#define SYNC_GET_ACT_SURFACE_EXISTS 1u
#define SYNC_GET_ACT_CREATE_ATTACH 2u
#define SYNC_GET_ACT_CREATE_INERT 3u

typedef struct DmabufParamsState {
    uint32_t plane_state;
    uint32_t nplanes;
    uint64_t modifiers[4];
} DmabufParamsState;

_Static_assert(sizeof(DmabufParamsState) == 40, "DmabufParamsState layout");
_Static_assert(offsetof(DmabufParamsState, modifiers) == 8, "DmabufParamsState modifiers");
_Static_assert(sizeof(WmwlSyncState) == 88, "WmwlSyncState layout");
_Static_assert(offsetof(WmwlSyncState, acquire_handle) == 40, "WmwlSyncState handles");
_Static_assert(offsetof(WmwlSyncState, acquire_source) == 80, "WmwlSyncState source tail");

extern uint32_t wmwl_dmabuf_dimensions_valid(int32_t width, int32_t height);
extern uint32_t wmwl_dmabuf_rgb_bpp(uint32_t format);
extern uint32_t wmwl_dmabuf_extension_has(const uint8_t *list, size_t list_len,
                                          const uint8_t *name, size_t name_len);
extern uint32_t wmwl_dmabuf_probe_action(uint32_t import_ext, uint32_t modifiers_ext);
extern uint32_t wmwl_dmabuf_select_formats(const int32_t *fmts, size_t fmts_len,
                                           int32_t *out, size_t out_len, uint32_t cap);
extern uint32_t wmwl_dmabuf_select_modifiers(const uint64_t *mods, size_t mods_len,
                                             const int32_t *external, size_t external_len,
                                             uint64_t *out, size_t out_len, uint32_t cap);
extern uint32_t wmwl_dmabuf_params_add(DmabufParamsState *state, uint32_t index,
                                       uint64_t modifier);
extern uint32_t wmwl_dmabuf_params_create_prepare(DmabufParamsState *state,
                                                  int32_t width, int32_t height);
extern uint32_t wmwl_dmabuf_params_create_finish(DmabufParamsState *state,
                                                 uint32_t import_ok,
                                                 uint32_t format_supported,
                                                 uint32_t immediate);
extern void wmwl_dmabuf_params_take_planes(DmabufParamsState *state);
extern uint32_t wmwl_dmabuf_encode_entry(uint32_t format, uint64_t modifier,
                                         uint8_t *out, size_t out_len);
extern uint32_t wmwl_dmabuf_encode_device(uint64_t device, uint8_t *out, size_t out_len);
extern uint32_t wmwl_dmabuf_bind_plan(uint32_t version);
extern uint32_t wmwl_dmabuf_feedback_plan(uint32_t main_device_present,
                                          uint32_t scanout_device_present,
                                          uint32_t scanout_entries);
extern uint64_t wmwl_dmabuf_feedback_counts(const uint32_t *formats, size_t formats_len,
                                            const int32_t *mod_counts,
                                            size_t mod_counts_len);
extern uint64_t wmwl_dmabuf_feedback_indices(const uint32_t *formats, size_t formats_len,
                                             const int32_t *mod_counts,
                                             size_t mod_counts_len,
                                             uint16_t *all_indices, size_t all_len,
                                             uint16_t *scanout_indices,
                                             size_t scanout_len);
extern uint32_t wmwl_wl_drm_bind_plan(uint32_t version, uint32_t import_ok,
                                      uint32_t format_count);
extern uint64_t wmwl_wl_drm_prime_plan(uint32_t host_valid, uint32_t fd_valid,
                                       int32_t width, int32_t height,
                                       uint32_t format_supported, uint32_t import_ok,
                                       int32_t offset0, int32_t stride0,
                                       int32_t offset1, int32_t stride1,
                                       int32_t offset2, int32_t stride2);
extern uint32_t wmwl_dmabuf_modifier_attrs_enabled(uint32_t modifiers_ok,
                                                   uint32_t modifier_valid);
extern void wmwl_dmabuf_sync_init(WmwlSyncState *state);
extern uint32_t wmwl_sync_should_import(uint32_t fd_valid, uint32_t drm_available);
extern uint32_t wmwl_sync_point_ready_decision(uint32_t handle_valid,
                                               uint32_t drm_available,
                                               uint32_t kernel_ready);
extern uint32_t wmwl_sync_signal_allowed(uint32_t handle_valid, uint32_t drm_available);
extern uint32_t wmwl_sync_surface_ready(const WmwlSyncState *state);
extern uint32_t wmwl_sync_pump_apply(WmwlSyncState *state, uint32_t can_apply);
extern uint32_t wmwl_sync_pump_sample(WmwlSyncState *state, uint32_t ready);
extern uint32_t wmwl_sync_surface_commit(WmwlSyncState *state, uint32_t attach_pending,
                                         uint32_t committed_present,
                                         uint32_t pending_buffer_present);
extern uint32_t wmwl_sync_surface_presented(WmwlSyncState *state);
extern uint32_t wmwl_sync_surface_reset(WmwlSyncState *state);
extern uint32_t wmwl_sync_surface_destroy(WmwlSyncState *state, uint64_t token,
                                          uint32_t live);
extern uint32_t wmwl_sync_point_set(WmwlSyncState *state, uint32_t live,
                                    uint32_t acquire, int32_t handle, uint64_t point);
extern uint32_t wmwl_sync_get_surface_decide(uint32_t surface_live,
                                             uint32_t syncobj_present);

/* Defined with the import checks below; used for the scanout tranche filter. */
static int fourcc_rgb_bpp(uint32_t format);
/* Feedback wire helpers (defined above the protocol handlers). */
static void dmabuf_feedback_send_device(struct wl_resource *res, dev_t dev, int target);

/* ------------------------------------------------------------------------- */
/* Format probing                                                             */
/* ------------------------------------------------------------------------- */

/* Wire encoders shared by feedback_send and the native encoding tests. */
static size_t dmabuf_encode_format_entry(uint8_t *out, uint32_t format, uint64_t modifier) {
    if (out == NULL) return 0;
    return (size_t)wmwl_dmabuf_encode_entry(format, modifier, out, 16u);
}

static size_t dmabuf_encode_device(uint8_t *out, size_t cap, dev_t device) {
    if (out == NULL) return 0;
    return (size_t)wmwl_dmabuf_encode_device((uint64_t)device, out, cap);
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
    if (!list || !name || !name[0]) return 0;
    return wmwl_dmabuf_extension_has((const uint8_t *)list, strlen(list),
                                     (const uint8_t *)name, strlen(name)) != 0u;
}

/* Fill `out` with up to `cap` indices into `fmts`, prioritizing core 32-bit
 * RGB formats so drivers reporting >32 formats cannot evict ARGB8888/XRGB8888. */
static int dmabuf_select_format_indices(const EGLint *fmts, int count, int *out, int cap) {
    if (count <= 0 || cap <= 0 || out == NULL) return 0;
    return (int)wmwl_dmabuf_select_formats((const int32_t *)fmts, (size_t)count,
                                           out, (size_t)count, (uint32_t)cap);
}

/* Filter out external-only modifiers and keep up to `cap` modifiers, placing
 * DRM_FORMAT_MOD_LINEAR first when supported so >16-modifier drivers cannot
 * drop it. */
static int dmabuf_select_modifiers(const EGLuint64KHR *mods, const EGLBoolean *external,
                                   int count, uint64_t *out, int cap) {
    if (count <= 0 || cap <= 0 || out == NULL) return 0;
    const int32_t *ext = external != NULL ? (const int32_t *)external : NULL;
    size_t ext_len = external != NULL ? (size_t)count : 0u;
    return (int)wmwl_dmabuf_select_modifiers((const uint64_t *)mods, (size_t)count,
                                             ext, ext_len, out, (size_t)cap,
                                             (uint32_t)cap);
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
    uint32_t import_ext = egl_extension(ext, "EGL_EXT_image_dma_buf_import") ? 1u : 0u;
    uint32_t modifiers_ext = egl_extension(ext, "EGL_EXT_image_dma_buf_import_modifiers") ? 1u : 0u;
    uint32_t probe = wmwl_dmabuf_probe_action(import_ext, modifiers_ext);
    if (probe == DMABUF_PROBE_ACT_ABORT) {
        fprintf(stderr, "instantwm: EGL_EXT_image_dma_buf_import unavailable; clients will use wl_shm\n");
        return;
    }
    h->dmabuf_import_ok = 1;

    if (probe == DMABUF_PROBE_ACT_MODIFIERS) {
        h->dmabuf_modifiers_ok = 1;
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
        h->dmabuf_modifiers_ok = 0;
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

static const struct zwp_linux_dmabuf_feedback_v1_interface feedback_impl = {
    .destroy = wmwl_resource_release,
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
    uint64_t counts = wmwl_dmabuf_feedback_counts(
        h->dmabuf_formats, (size_t)h->dmabuf_format_count,
        (const int32_t *)(const void *)h->dmabuf_mod_counts,
        (size_t)h->dmabuf_format_count);
    uint32_t entries = (uint32_t)counts;
    uint32_t scanout_entries = (uint32_t)(counts >> 32u);
    /* v4 requires a real main device (clients open it to pick their GPU). A
     * zero dev_t makes Mesa try /dev/char/0:0 and fail EGL init, so never
     * marshal one: dmabuf_register only advertises v4 when a node exists. */
    uint32_t plan = wmwl_dmabuf_feedback_plan(
        main_dev != 0 ? 1u : 0u,
        h->dmabuf_scanout_device != 0 ? 1u : 0u, scanout_entries);
    if ((plan & DMABUF_FEEDBACK_ACT_FORMAT_TABLE) == 0u) {
        if ((plan & DMABUF_FEEDBACK_ACT_DONE) != 0u)
            zwp_linux_dmabuf_feedback_v1_send_done(res);
        return;
    }
    size_t size = (size_t)entries * 16u;
    int fd = memfd_create("instantwm-dmabuf-feedback", MFD_CLOEXEC);
    if (fd < 0 || (size > 0 && ftruncate(fd, (off_t)size) != 0)) {
        if (fd >= 0) close(fd);
        if ((plan & DMABUF_FEEDBACK_ACT_DONE) != 0u)
            zwp_linux_dmabuf_feedback_v1_send_done(res);
        return;
    }
    uint8_t *map = size > 0 ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : NULL;
    if (size > 0 && map == MAP_FAILED) {
        close(fd);
        if ((plan & DMABUF_FEEDBACK_ACT_DONE) != 0u)
            zwp_linux_dmabuf_feedback_v1_send_done(res);
        return;
    }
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

    if ((plan & DMABUF_FEEDBACK_ACT_MAIN_DEVICE) != 0u)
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
    uint32_t all_count = 0;
    uint32_t scanout_count = 0;
    if (all_indices != NULL) {
        uint64_t built = wmwl_dmabuf_feedback_indices(
            h->dmabuf_formats, (size_t)h->dmabuf_format_count,
            (const int32_t *)(const void *)h->dmabuf_mod_counts,
            (size_t)h->dmabuf_format_count,
            all_indices, (size_t)entries,
            scanout_indices != NULL ? scanout_indices : NULL,
            scanout_indices != NULL ? (size_t)entries : 0u);
        all_count = (uint32_t)built;
        scanout_count = (uint32_t)(built >> 32u);
    }
    if ((plan & DMABUF_FEEDBACK_ACT_SCANOUT_TRANCHE) != 0u
        && all_indices != NULL && scanout_indices != NULL && scanout_count > 0u) {
        dmabuf_feedback_send_tranche(res, h->dmabuf_scanout_device,
            ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT,
            scanout_indices, (int)scanout_count);
    }
    if ((plan & DMABUF_FEEDBACK_ACT_RENDER_TRANCHE) != 0u) {
        if (all_indices != NULL) {
            dmabuf_feedback_send_tranche(res, main_dev, 0, all_indices, (int)all_count);
        } else {
            dmabuf_feedback_send_tranche(res, main_dev, 0, NULL, 0);
        }
    }
    free(all_indices);
    free(scanout_indices);
    if ((plan & DMABUF_FEEDBACK_ACT_DONE) != 0u)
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

_Static_assert(ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED == 0 &&
               ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX == 1 &&
               ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET == 2 &&
               ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE == 3 &&
               ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT == 4 &&
               ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS == 5,
               "Blood params error ABI");

typedef struct WmwlDmabufParams {
    struct wl_resource *resource;
    DmabufParamsState state;
    int fds[4];
    uint32_t offsets[4];
    uint32_t strides[4];
} WmwlDmabufParams;

static void params_cleanup(WmwlDmabufParams *p) {
    for (int i = 0; i < (int)p->state.nplanes && i < 4; i++) {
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

static void params_add(struct wl_client *client, struct wl_resource *res, int32_t fd,
                       uint32_t plane_idx, uint32_t offset, uint32_t stride,
                       uint32_t modifier_hi, uint32_t modifier_lo) {
    (void)client;
    WmwlDmabufParams *p = wl_resource_get_user_data(res);
    if (p == NULL) { close(fd); return; }
    uint64_t modifier = ((uint64_t)modifier_hi << 32) | modifier_lo;
    uint32_t action = wmwl_dmabuf_params_add(&p->state, plane_idx, modifier);
    if (action != DMABUF_PARAM_ACT_ADD_OK) {
        close(fd);
        int code = ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED;
        if (action == DMABUF_PARAM_ACT_ADD_ERR_PLANE_IDX)
            code = ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX;
        else if (action == DMABUF_PARAM_ACT_ADD_ERR_PLANE_SET)
            code = ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET;
        wl_resource_post_error(res, code, "cannot add plane %u", plane_idx);
        return;
    }
    p->fds[plane_idx] = fd;
    p->offsets[plane_idx] = offset;
    p->strides[plane_idx] = stride;
}

/* Shared create/create_immed body. `immediate` means the client passed the
 * wl_buffer id itself and no created event is sent on success. */
static void params_create(WmwlHost *h, struct wl_client *client, struct wl_resource *res,
                          int32_t width, int32_t height, uint32_t format, uint32_t flags,
                          uint32_t buffer_id, int immediate) {
    WmwlDmabufParams *p = wl_resource_get_user_data(res);
    if (p == NULL) return;
    uint32_t action = wmwl_dmabuf_params_create_prepare(&p->state, width, height);
    if (action != DMABUF_PARAM_ACT_CREATE_READY) {
        if (action == DMABUF_PARAM_ACT_CREATE_ERR_INVALID_DIMENSIONS) {
            wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS,
                                   "invalid dimensions %dx%d", width, height);
        } else if (action == DMABUF_PARAM_ACT_CREATE_ERR_INCOMPLETE) {
            wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                                   "missing DMA-BUF planes");
        } else if (action == DMABUF_PARAM_ACT_CREATE_ERR_INVALID_FORMAT) {
            wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                                   "planes use different modifiers");
        } else {
            wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                                   "params already used");
        }
        return;
    }
    /* The per-plane modifiers from add() are the buffer modifier: they must
     * agree (the v5 rule) and the pair must be advertised. */
    uint64_t modifier = p->state.modifiers[0];
    int nplanes = (int)p->state.nplanes;
    (void)flags;
    dmabuf_probe(h);
    int supported = 0;
    if (h->dmabuf_import_ok) supported = dmabuf_supported(h, format, modifier) ? 1 : 0;
    action = wmwl_dmabuf_params_create_finish(
        &p->state, h->dmabuf_import_ok ? 1u : 0u, supported ? 1u : 0u,
        immediate ? 1u : 0u);
    if (action == DMABUF_PARAM_ACT_FAILED || action == DMABUF_PARAM_ACT_FAILED_IMMEDIATE) {
        if (immediate) {
            /* No id was consumed: reply with failed and an inert object is
             * not needed (the protocol allows a failed event here too). */
            struct wl_resource *dead = wl_resource_create(client, &wl_buffer_interface, 1, buffer_id);
            if (dead != NULL) wl_resource_set_implementation(dead, &buffer_impl, NULL, NULL);
        }
        zwp_linux_buffer_params_v1_send_failed(res);
        return;
    }
    if (action != DMABUF_PARAM_ACT_CREATED && action != DMABUF_PARAM_ACT_CREATED_IMMEDIATE) {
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
    b->nplanes = nplanes;
    b->egl_image = EGL_NO_IMAGE_KHR;
    for (int i = 0; i < nplanes; i++) {
        b->plane_fd[i] = p->fds[i];
        b->plane_offset[i] = p->offsets[i];
        b->plane_stride[i] = p->strides[i];
        p->fds[i] = -1;
    }
    wmwl_dmabuf_params_take_planes(&p->state);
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
    .destroy = wmwl_resource_release,
    .add = params_add,
    .create = params_create_req,
    .create_immed = params_create_immediate,
};

/* ------------------------------------------------------------------------- */
/* linux-dmabuf manager                                                       */
/* ------------------------------------------------------------------------- */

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
    .destroy = wmwl_resource_release,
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
    uint32_t plan = wmwl_dmabuf_bind_plan(version);
    if ((plan & DMABUF_BIND_ACT_FORMATS) != 0u) {
        for (int i = 0; i < h->dmabuf_format_count; i++) {
            zwp_linux_dmabuf_v1_send_format(res, h->dmabuf_formats[i]);
            if ((plan & DMABUF_BIND_ACT_MODIFIERS) != 0u) {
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
    if (wmwl_dmabuf_dimensions_valid(b->w, b->h) == 0u) return 0;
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
            if (wmwl_dmabuf_modifier_attrs_enabled(
                    h->dmabuf_modifiers_ok ? 1u : 0u,
                    b->modifier != DRM_FORMAT_MOD_INVALID ? 1u : 0u) != 0u) {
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
    if (wmwl_sync_should_import(fd >= 0 ? 1u : 0u, g_host.drm_fd >= 0 ? 1u : 0u) == 0u) {
        if (fd >= 0) close(fd);
        return -1;
    }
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
    int handle_valid = handle >= 0;
    int drm_available = h->drm_fd >= 0;
    int kernel_ready = 0;
    if (handle_valid && drm_available) {
        uint32_t hd = (uint32_t)handle;
        int rc = drmSyncobjTimelineWait(h->drm_fd, &hd, &point, 1, 0,
                                        DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL);
        kernel_ready = rc == 0;
    }
    return wmwl_sync_point_ready_decision(
        handle_valid ? 1u : 0u, drm_available ? 1u : 0u,
        kernel_ready ? 1u : 0u) != 0u;
}

static void sync_signal(WmwlHost *h, int handle, uint64_t point) {
    if (wmwl_sync_signal_allowed(handle >= 0 ? 1u : 0u,
                                 h->drm_fd >= 0 ? 1u : 0u) == 0u) return;
    uint32_t hd = (uint32_t)handle;
    drmSyncobjTimelineSignal(h->drm_fd, &hd, &point, 1);
}

int sync_surface_ready(WmwlSurface *s) {
    return wmwl_sync_surface_ready(&s->sync) != 0u;
}

/* Signal a release point: the client's release timeline must advance whenever
 * the compositor is done with the buffer - a newer commit superseded it or the
 * surface is going away - or the client can wait forever before reusing it. */
static void sync_release_signal(WmwlHost *h, int handle, uint64_t point) {
    NESTED_DEBUG("sync release signal handle=%d point=%llu\n", handle, (unsigned long long)point);
    sync_signal(h, handle, point);
}

static void sync_remove_source(WmwlSyncState *state) {
    if (state->acquire_source != NULL) {
        wl_event_source_remove(state->acquire_source);
        state->acquire_source = NULL;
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
        uint32_t can_apply = (!s->attach_pending && s->pending_buffer == NULL) ? 1u : 0u;
        (void)wmwl_sync_pump_apply(&s->sync, can_apply);
        /* A fence that signals during submission belongs to the next
         * frame. Drawing, feedback and release must see the same answer. */
        if (s->sync.acquire_set != 0u) {
            int ready = sync_point_ready(h, s->sync.acquire_handle,
                                         s->sync.acquire_point);
            uint32_t action = wmwl_sync_pump_sample(&s->sync, ready ? 1u : 0u);
            if ((action & SYNC_ACT_MARK_DIRTY) != 0u) mark_dirty(h);
        }
    }
}

/* Surface destroy: consume every sync point. Committed and pending release
 * points are signalled (the buffers will not be read again), acquire handles
 * are dropped, and the syncobj surface object is made inert so it cannot
 * dereference the freed surface. */
void sync_surface_reset(WmwlSurface *s) {
    WmwlSyncState old = s->sync;
    uint32_t action = wmwl_sync_surface_reset(&s->sync);
    if ((action & SYNC_ACT_REMOVE_SOURCE) != 0u) sync_remove_source(&s->sync);
    if ((action & SYNC_ACT_SIGNAL_RELEASE) != 0u)
        sync_release_signal(s->host, old.release_handle, old.release_point);
    if ((action & SYNC_ACT_SIGNAL_PENDING_RELEASE) != 0u)
        sync_release_signal(s->host, old.pending_release_handle, old.pending_release_point);
    if ((action & SYNC_ACT_DROP_ACQUIRE) != 0u)
        sync_handle_drop(s->host, old.acquire_handle);
    if ((action & SYNC_ACT_DROP_RELEASE) != 0u)
        sync_handle_drop(s->host, old.release_handle);
    if ((action & SYNC_ACT_DROP_PENDING_ACQUIRE) != 0u)
        sync_handle_drop(s->host, old.pending_acquire_handle);
    if ((action & SYNC_ACT_DROP_PENDING_RELEASE) != 0u)
        sync_handle_drop(s->host, old.pending_release_handle);
    if ((action & SYNC_ACT_DETACH_RESOURCE) != 0u && old.syncobj_res != NULL) {
        wl_resource_set_user_data(old.syncobj_res, NULL);
    }
}

void sync_surface_commit(WmwlSurface *s) {
    int committed = !s->pending_detach &&
        (s->pending_buffer != NULL || s->buffer != NULL);
    WmwlSyncState old = s->sync;
    uint32_t action = wmwl_sync_surface_commit(
        &s->sync, s->attach_pending ? 1u : 0u,
        committed ? 1u : 0u, s->pending_buffer != NULL ? 1u : 0u);
    if ((action & SYNC_ACT_ERR_NO_ACQUIRE) != 0u) {
        wl_resource_post_error(old.syncobj_res,
                               WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_ACQUIRE_POINT,
                               "buffer committed without acquire point");
    }
    if ((action & SYNC_ACT_ERR_NO_BUFFER) != 0u) {
        wl_resource_post_error(old.syncobj_res,
                               WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_BUFFER,
                               "acquire point without buffer");
    }
    /* This commit supersedes the previous points: signal the old release
     * point before dropping the handle (the old buffer will not be drawn). */
    if ((action & SYNC_ACT_SIGNAL_RELEASE) != 0u)
        sync_release_signal(s->host, old.release_handle, old.release_point);
    if ((action & SYNC_ACT_REMOVE_SOURCE) != 0u) sync_remove_source(&s->sync);
    if ((action & SYNC_ACT_DROP_ACQUIRE) != 0u)
        sync_handle_drop(s->host, old.acquire_handle);
    if ((action & SYNC_ACT_DROP_RELEASE) != 0u)
        sync_handle_drop(s->host, old.release_handle);
    if ((action & SYNC_ACT_CLEAR_ATTACH_PENDING) != 0u) s->attach_pending = 0;
}

void sync_surface_presented(WmwlSurface *s) {
    WmwlSyncState old = s->sync;
    uint32_t action = wmwl_sync_surface_presented(&s->sync);
    if ((action & SYNC_ACT_SIGNAL_RELEASE) != 0u)
        sync_release_signal(s->host, old.release_handle, old.release_point);
    if ((action & SYNC_ACT_REMOVE_SOURCE) != 0u) sync_remove_source(&s->sync);
    if ((action & SYNC_ACT_DROP_ACQUIRE) != 0u)
        sync_handle_drop(s->host, old.acquire_handle);
    if ((action & SYNC_ACT_DROP_RELEASE) != 0u)
        sync_handle_drop(s->host, old.release_handle);
}

/* --- syncobj resources --- */

static void timeline_resource_destroy(struct wl_resource *res) {
    WmwlSyncTimeline *t = wl_resource_get_user_data(res);
    if (t == NULL) return;
    if (t->fd >= 0) close(t->fd);
    free(t);
}

static const struct wp_linux_drm_syncobj_timeline_v1_interface timeline_impl = {
    .destroy = wmwl_resource_release,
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

static void syncobj_surface_resource_destroy(struct wl_resource *res) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    uint64_t token = (uint64_t)(uintptr_t)res;
    if (s == NULL) {
        WmwlSyncState dummy;
        wmwl_dmabuf_sync_init(&dummy);
        (void)wmwl_sync_surface_destroy(&dummy, token, 0u);
        return;
    }
    WmwlSyncState old = s->sync;
    /* Committed points keep working (the protocol says they are not unset),
     * but points staged since the last commit are discarded: signal the
     * pending release so a client waiting on it cannot stall. */
    uint32_t action = wmwl_sync_surface_destroy(&s->sync, token, 1u);
    if ((action & SYNC_ACT_SIGNAL_PENDING_RELEASE) != 0u)
        sync_release_signal(s->host, old.pending_release_handle, old.pending_release_point);
    if ((action & SYNC_ACT_DROP_PENDING_ACQUIRE) != 0u)
        sync_handle_drop(s->host, old.pending_acquire_handle);
    if ((action & SYNC_ACT_DROP_PENDING_RELEASE) != 0u)
        sync_handle_drop(s->host, old.pending_release_handle);
}

static void syncobj_set_point(struct wl_resource *res, struct wl_resource *timeline,
                              uint32_t hi, uint32_t lo, int acquire) {
    WmwlSurface *s = wl_resource_get_user_data(res);
    uint64_t point = ((uint64_t)hi << 32) | lo;
    if (s == NULL) {
        WmwlSyncState dummy;
        wmwl_dmabuf_sync_init(&dummy);
        (void)wmwl_sync_point_set(&dummy, 0u, acquire ? 1u : 0u, -1, point);
        return;
    }
    WmwlSyncTimeline *t = timeline != NULL ? wl_resource_get_user_data(timeline) : NULL;
    int fd = t != NULL && t->fd >= 0 ? fcntl(t->fd, F_DUPFD_CLOEXEC, 0) : -1;
    int handle = sync_import_fd(fd);
    WmwlSyncState old = s->sync;
    uint32_t action = wmwl_sync_point_set(
        &s->sync, 1u, acquire ? 1u : 0u, handle, point);
    if ((action & SYNC_ACT_DROP_PENDING_ACQUIRE) != 0u)
        sync_handle_drop(s->host, old.pending_acquire_handle);
    if ((action & SYNC_ACT_DROP_PENDING_RELEASE) != 0u)
        sync_handle_drop(s->host, old.pending_release_handle);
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
    .destroy = wmwl_resource_release,
    .set_acquire_point = syncobj_set_acquire,
    .set_release_point = syncobj_set_release,
};

static void syncobj_get_surface(struct wl_client *client, struct wl_resource *res,
                                uint32_t id, struct wl_resource *surface) {
    WmwlSurface *s = wl_resource_get_user_data(surface);
    uint32_t decide = wmwl_sync_get_surface_decide(
        s != NULL ? 1u : 0u,
        (s != NULL && s->sync.syncobj_res != NULL) ? 1u : 0u);
    if (decide == SYNC_GET_ACT_SURFACE_EXISTS) {
        wl_resource_post_error(res, WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_SURFACE_EXISTS,
                               "surface already has a syncobj object");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &wp_linux_drm_syncobj_surface_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    if (s != NULL) s->sync.syncobj_res = r;
    wl_resource_set_implementation(r, &syncobj_surface_impl, s, syncobj_surface_resource_destroy);
}

static const struct wp_linux_drm_syncobj_manager_v1_interface syncobj_manager_impl = {
    .destroy = wmwl_resource_release,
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
    int host_valid = h != NULL;
    int fd_valid = fd >= 0;
    /* Mesa wl_drm v2 carries no modifier. Let EGL infer the layout from
     * the fd. Explicit modifier validation belongs to linux-dmabuf. */
    int known = 0;
    if (host_valid && fd_valid) known = dmabuf_format_supported(h, format);
    uint64_t plan = wmwl_wl_drm_prime_plan(
        host_valid ? 1u : 0u, fd_valid ? 1u : 0u, width, height,
        known ? 1u : 0u, (host_valid && h->dmabuf_import_ok) ? 1u : 0u,
        offset0, stride0, offset1, stride1, offset2, stride2);
    uint32_t action = (uint32_t)plan;
    int nplanes = (int)(plan >> 32u);
    if (action == WL_DRM_PRIME_ACT_ERROR) {
        if (fd >= 0) close(fd);
        wl_resource_post_error(res, 0, "wl_drm invalid prime buffer");
        return;
    }
    if (action == WL_DRM_PRIME_ACT_REJECT) {
        close(fd);
        struct wl_resource *dead = wl_resource_create(client, &wl_buffer_interface, 1, id);
        if (dead != NULL) wl_resource_set_implementation(dead, &buffer_impl, NULL, NULL);
        return;
    }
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
    uint32_t plan = wmwl_wl_drm_bind_plan(
        version, h->dmabuf_import_ok ? 1u : 0u, (uint32_t)h->dmabuf_format_count);
    if ((plan & WL_DRM_BIND_ACT_DEVICE) != 0u) {
        const char *name = h->wl_drm_device[0] != 0 ? h->wl_drm_device : "drm-test";
        wl_drm_send_device(res, name);
    }
    uint32_t last_format = 0;
    int have_last = 0;
    if ((plan & WL_DRM_BIND_ACT_FORMATS) != 0u) {
        for (int i = 0; i < h->dmabuf_format_count; i++) {
            if (have_last && h->dmabuf_formats[i] == last_format) continue;
            wl_drm_send_format(res, h->dmabuf_formats[i]);
            last_format = h->dmabuf_formats[i];
            have_last = 1;
        }
    }
    if ((plan & WL_DRM_BIND_ACT_CAPABILITIES) != 0u) {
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
    return (int)wmwl_dmabuf_rgb_bpp(format);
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
    if (wmwl_dmabuf_modifier_attrs_enabled(
            h->dmabuf_modifiers_ok ? 1u : 0u,
            modifier != DRM_FORMAT_MOD_INVALID ? 1u : 0u) != 0u) {
        attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT; attrs[n++] = (EGLint)(modifier & 0xFFFFFFFFu);
        attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT; attrs[n++] = (EGLint)(modifier >> 32);
    }
    attrs[n++] = EGL_NONE;
    EGLImageKHR img = p_eglCreateImage(h->egl_display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    if (img != EGL_NO_IMAGE_KHR && p_eglDestroyImage != NULL) p_eglDestroyImage(h->egl_display, img);
    close(fd);
    return img != EGL_NO_IMAGE_KHR;
}
