/*
 * wayland_drm.c - DRM/KMS bare-metal session host (wayland_drm.blood).
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"



/* ------------------------------------------------------------------------- */
/* DRM/KMS bare-metal session host (wayland_drm.blood)                        */
/* ------------------------------------------------------------------------- */
/*
 * This is the additive DRM counterpart of the nested host above. It runs the
 * same compositor server (g_host, created by wmwl_open_headless) but takes its
 * output from KMS and its input from libinput instead of a parent compositor:
 *
 *   seat (libseat) -> /dev/dri/cardN -> KMS + GBM + EGL -> atomic page flips
 *   libinput over udev -> WmwlEvent queue (same vocabulary as the nested host)
 *
 * Rust correspondence: init/drm.rs (GPU/session bring-up), runtime/drm/
 * devices.rs (device ownership), frames.rs (flip scheduling), input/drm.rs
 * (libinput dispatch, lid switch, device configuration) and runtime/drm.rs
 * (session/VT handling).
 *
 * TODO(hw): validate physical scanout and libinput delivery on a dedicated seat.
 * Known simplifications:
 * - one EGL renderer, with blocking KMS submissions on secondary cards.
 * - the lid policy disables/enables whole outputs (drmModeSetCrtc), no
 *   per-head transaction machinery;
 * - libinput touch maps normalized coordinates through the per-device
 *   map_to_output selector / LIBINPUT_OUTPUT_NAME / automatic output transform
 *   rules (matching Rust input/drm.rs + input/touch.rs) into host touch
 *   delivery; hardware event extraction itself stays TODO(hw), pointer
 *   absolute devices keep mapping across the whole layout;
 * - the primary-plane scanout optimization is not implemented: every frame is
 *   composited by GL into the primary plane. Plane rotation/zpos/IN_FORMATS
 *   are discovered but only recorded (see drm_pick_primary_plane).
 */

#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <poll.h>

#include <linux/input.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <gbm.h>
#include <drm_fourcc.h>
#include <libseat.h>
#include <libinput.h>
#include <libudev.h>

#define WMDRM_MAX_OUTPUTS 8
#define WMDRM_MAX_CRTCS 8
#define WMDRM_MAX_MODES 32
#define WMDRM_MAX_DEVICES 16
#define WMDRM_MAX_TABLET_TOOLS 16
#define WMDRM_MAX_FBS (WMDRM_MAX_OUTPUTS * 4 + 1)
#define WMDRM_MAX_LIDS 8
#define WMDRM_MAX_EXTRA_PLANES 32

/* Session event kinds (match DRM_SESSION_EVENT_* in wayland_drm.blood). */
#define WMDRM_SESSION_EVENT_PAUSE 1u
#define WMDRM_SESSION_EVENT_RESUME 2u
#define WMDRM_SESSION_EVENT_HOTPLUG 3u

/* Input capability bits (match DRM_DEV_CAP_* in wayland_drm.blood). */
#define WMDRM_CAP_KEYBOARD 1u
#define WMDRM_CAP_POINTER 2u
#define WMDRM_CAP_TOUCH 4u
#define WMDRM_CAP_GESTURE 8u
#define WMDRM_CAP_SWITCH 16u

/* DRM-only event kinds (match WLDRM_EV_* in wayland_drm.blood). Shared with
 * the nested host's WM_EVENT_TOUCH_* vocabulary. */
#define WMDRM_EV_TOUCH_BEGIN WM_EVENT_TOUCH_BEGIN
#define WMDRM_EV_TOUCH_END WM_EVENT_TOUCH_END

/* Wire structs shared with wayland_drm.blood (keep both sides in sync). */
typedef struct WmDrmOutput {
    uint8_t name[32];
    uint32_t connector;
    uint32_t crtc;
    int32_t x, y;
    int32_t width, height;
    uint32_t refresh_mhz;
    uint32_t enabled;
    uint32_t internal;
    uint32_t mode_count;
    uint32_t mirrored;
    /* Current presentation transform/scale reported to Blood (wl_output
     * transform 0..7, scale x1000). Appended to the private wire struct;
     * wayland_drm.blood keeps the matching layout. */
    uint32_t transform;
    uint32_t scale_milli;
} WmDrmOutput;

typedef struct WmDrmInputDevice {
    uint8_t sysname[32];
    uint8_t name[64];
    uint32_t caps;
    uint32_t pad;
} WmDrmInputDevice;

/* A device fd opened through the seat (needed to close it again). */
typedef struct WmDrmDev {
    int fd;
    int device_id;
} WmDrmDev;

/* Lid switch bookkeeping: initial state is captured on open (EVIOCGSW) and
 * advanced by libinput switch events, like Rust LidAwareInputInterface. */
typedef struct WmDrmLid {
    char sysname[32];
    struct libinput_device *dev;
    int known;
    int closed;
} WmDrmLid;

/* One libinput tablet/pad device mapped to host wayland_tablet indices. */
typedef struct WmDrmTabletDev {
    struct libinput_device *dev;
    int tablet_idx;
    int pad_idx;
    uint32_t pad_mode;
    int pad_mode_valid;
} WmDrmTabletDev;

/* One libinput tool descriptor mapped to a host tool index. `tool` is
 * cleared on proximity out because libinput may free the pointer then. */
typedef struct WmDrmToolEntry {
    struct libinput_tablet_tool *tool;
    int host_idx;
    int tablet_idx;
    uint32_t li_type;
    uint64_t serial;
    uint64_t tool_id;
} WmDrmToolEntry;

typedef struct WmDrmPlaneReset {
    uint32_t id;
    uint32_t fb_prop;
    uint32_t crtc_prop;
} WmDrmPlaneReset;

typedef struct WmDrmCrtc {
    uint32_t id;
    uint32_t index;          /* position in drmModeRes.crtcs: possible_crtcs bit */
    uint32_t plane_id;       /* compatible primary plane */
    uint32_t mode_prop, active_prop;
    uint32_t p_fb, p_crtc, p_src_x, p_src_y, p_src_w, p_src_h;
    uint32_t p_crtc_x, p_crtc_y, p_crtc_w, p_crtc_h;
    /* Non-primary (cursor/overlay) planes usable by this CRTC. The compositor
     * composites everything into the primary plane, so any plane left active
     * by a previous DRM master (for example GDM's hardware cursor) must be
     * reset to CRTC_ID=0/FB_ID=0. */
    uint32_t extra_plane_count;
    WmDrmPlaneReset extra_planes[WMDRM_MAX_EXTRA_PLANES];
} WmDrmCrtc;

typedef struct WmDrmCard {
    int fd, removed;
    char path[PATH_MAX];
} WmDrmCard;

typedef struct WmDrmConn {
    int fd, legacy, importable, displaylink;
    uint32_t id;
    uint32_t crtc_prop;
    uint32_t possible_crtcs;
    int internal;
    int non_desktop;
    uint32_t lessee;
    int crtc_index;          /* index into WmDrm.crtcs, -1 unassigned */
    int mode_index;
    int mode_count;
    drmModeModeInfo modes[WMDRM_MAX_MODES];
    char name[32];
} WmDrmConn;

typedef struct WmDrmFb {
    int fd;
    struct gbm_surface *owner;
    struct gbm_bo *bo;
    uint32_t fb;
} WmDrmFb;

typedef struct WmDrmCopy {
    uint32_t fb, handle, pitch;
    size_t size;
    void *pixels;
} WmDrmCopy;

typedef struct WmDrmOut {
    int fd;
    uint32_t route;
    WmDrmCopy copies[2];
    int current_copy;
    uint8_t *readback;
    int in_use;
    int enabled;
    int dirty;
    int needs_modeset;
    int conn_index;
    int crtc_index;
    uint32_t width, height;
    int32_t x, y;
    int32_t transform;       /* wl_output_transform 0..7 */
    int32_t scale_milli;     /* presentation scale x1000 (default 1000) */
    WmwlMirror mirror;
    struct gbm_surface *gbm;
    EGLSurface egl;
    struct gbm_bo *front;     /* currently scanned out */
    struct gbm_bo *pending;   /* locked, flip in flight */
    uintptr_t flip_cookie;
    uint32_t mode_blob;
} WmDrmOut;

/* --- touch output mapping configuration (wayland_drm.blood) ---------------
 * Blood pushes snapshots through special indices of wmwl_drm_input_config:
 * selector rules (sysname/name/type/wildcard -> map_to_output) and planned
 * output rect/transform/scale overrides from apply_monitor_config. Keeping
 * them in WmDrm lets touch events resolve the live config without touching
 * libinput device configuration; hardware absence still leaves the actual
 * event extraction/display transform TODO(hw). */
#define WMDRM_TOUCH_PAYLOAD_MAX 8192
#define WMDRM_TOUCH_MAX_RULES 64
#define WMDRM_TOUCH_RULE_KEY_MAX 80
#define WMDRM_TOUCH_RULE_TARGET_MAX 80
#define WMDRM_TOUCH_MAX_OUTPUTS 16
#define WMDRM_TOUCH_OUTPUT_NAME_MAX 64

/* Command indices in the high half of the wmwl_drm_input_config device index
 * space (must match DRM_CFG_CMD_* in wayland_drm.blood). */
#define WMDRM_CFG_CMD_RULES_BEGIN 0x80000000u
#define WMDRM_CFG_CMD_RULES_CHUNK 0x80000001u
#define WMDRM_CFG_CMD_RULES_COMMIT 0x80000002u
#define WMDRM_CFG_CMD_OUTPUTS_BEGIN 0x80000003u
#define WMDRM_CFG_CMD_OUTPUTS_CHUNK 0x80000004u
#define WMDRM_CFG_CMD_OUTPUTS_COMMIT 0x80000005u

typedef struct WmDrmTouchRule {
    char key[WMDRM_TOUCH_RULE_KEY_MAX];
    char target[WMDRM_TOUCH_RULE_TARGET_MAX];
} WmDrmTouchRule;

typedef struct WmDrmTouchOutputCfg {
    char name[WMDRM_TOUCH_OUTPUT_NAME_MAX];
    int enabled;
    int32_t x, y;
    int32_t raw_w, raw_h;
    int32_t transform;
    double scale;
} WmDrmTouchOutputCfg;

typedef struct WmDrmTouchConfig {
    WmDrmTouchRule rules[WMDRM_TOUCH_MAX_RULES];
    int rule_count;
    WmDrmTouchOutputCfg outputs[WMDRM_TOUCH_MAX_OUTPUTS];
    int output_count;
    uint8_t stage[WMDRM_TOUCH_PAYLOAD_MAX];
    size_t stage_len;
    size_t stage_expected; /* payload length announced by BEGIN */
    int stage_kind;      /* 0 none, 1 rules snapshot, 2 outputs snapshot */
    int stage_overflow;
} WmDrmTouchConfig;

typedef struct WmDrm {
    int open;
    struct libseat *seat;
    char seat_name[64];
    int seat_fd;
    struct wl_event_source *seat_source;
    struct udev *udev;
    struct udev_monitor *monitor;
    struct wl_event_source *monitor_source;
    int drm_fd;
    int legacy;
    WmDrmCard cards[WMDRM_MAX_OUTPUTS];
    int card_count;
    char drm_path[PATH_MAX];
    struct gbm_device *gbm;
    EGLDisplay egl_display;
    EGLContext egl_context;
    EGLConfig egl_config;
    struct wl_event_source *drm_source;
    struct libinput *li;
    struct wl_event_source *li_source;
    int session_active;
    int (*submit)(WmwlHost *);
    int devices_changed;
    uint8_t held_keys[WM_KEY_STATE_CAP];
    uint32_t seat_event;
    int hotplug_pending;
    int lid;                 /* -1 no switch known, 0 open, 1 closed */
    WmDrmLid lids[WMDRM_MAX_LIDS];
    int lid_count;
    WmDrmTabletDev tablet_devs[WMDRM_MAX_DEVICES];
    int tablet_dev_count;
    WmDrmToolEntry tablet_tools[WMDRM_MAX_TABLET_TOOLS];
    int tablet_tool_count;
    WmDrmDev devs[WMDRM_MAX_DEVICES + 2 * WMDRM_MAX_OUTPUTS + 1];
    int dev_count;
    uint64_t input_generation; /* invalidate queued pad indices on removal */
    struct libinput_device *input_devs[WMDRM_MAX_DEVICES];
    int input_dev_count;
    WmDrmTouchConfig touch_cfg;
    WmDrmCrtc crtcs[WMDRM_MAX_CRTCS + WMDRM_MAX_OUTPUTS];
    int crtc_count;
    WmDrmConn conns[WMDRM_MAX_OUTPUTS];
    int conn_count;
    WmDrmOut outs[WMDRM_MAX_OUTPUTS];
    int out_count;
    WmDrmFb fbs[WMDRM_MAX_FBS];
    int fb_count;
    int min_x, min_y;
    int width, height;
} WmDrm;

static WmDrm g_drm;
/* Synthetic DRM state for native touch-mapping tests (no GPU/seat needed).
 * Test hooks in this file accept this handle through the same entry points
 * production uses; hardware paths stay TODO(hw). */
static WmDrm g_test_drm;
static int g_test_drm_active = 0;

/* --- Blood policy hooks ---------------------------------------------------
 * The host reports raw mode/layout/lid/connector/path data and Blood owns the
 * policy (wayland_drm.blood). Slots start NULL; every caller keeps a correct
 * C fallback for that window, and native tests cross-check both sides. */
WmwlDrmAssignCrtcsFn g_wmwl_drm_assign_crtcs = NULL;
WmwlDrmBestModeFn g_wmwl_drm_best_mode = NULL;
WmwlDrmRelayoutFn g_wmwl_drm_relayout = NULL;
WmwlDrmLidAggregateFn g_wmwl_drm_lid_aggregate = NULL;
WmwlDrmConnectorNameFn g_wmwl_drm_connector_name = NULL;
WmwlDrmConnectorInternalFn g_wmwl_drm_connector_internal = NULL;
WmwlDrmCardNameFn g_wmwl_drm_card_name = NULL;
WmwlDrmSortPathsFn g_wmwl_drm_sort_paths = NULL;

void wmwl_set_drm_hooks(WmwlDrmAssignCrtcsFn assign_crtcs,
                        WmwlDrmBestModeFn best_mode,
                        WmwlDrmRelayoutFn relayout,
                        WmwlDrmLidAggregateFn lid_aggregate,
                        WmwlDrmConnectorNameFn connector_name,
                        WmwlDrmConnectorInternalFn connector_internal,
                        WmwlDrmCardNameFn card_name,
                        WmwlDrmSortPathsFn sort_paths) {
    g_wmwl_drm_assign_crtcs = assign_crtcs;
    g_wmwl_drm_best_mode = best_mode;
    g_wmwl_drm_relayout = relayout;
    g_wmwl_drm_lid_aggregate = lid_aggregate;
    g_wmwl_drm_connector_name = connector_name;
    g_wmwl_drm_connector_internal = connector_internal;
    g_wmwl_drm_card_name = card_name;
    g_wmwl_drm_sort_paths = sort_paths;
}

/* Blood @c_fn entries (wayland_drm.blood). Installed as defaults before the
 * first probe so production runs the Blood policy; the NULL fallbacks remain
 * for hosts/tests that never install hooks. */
extern uint32_t wmwl_drm_assign_crtcs(uint32_t crtc_count,
    const uint32_t *cand_masks, size_t cand_masks_len,
    const int32_t *preferred, size_t preferred_len,
    int32_t *out, size_t out_len);
extern int32_t wmwl_drm_best_mode(const WmDrmModeInfo *modes, size_t count);
extern uint64_t wmwl_drm_relayout(const WmDrmRelayoutInput *in, size_t count,
                                  int32_t *out_x, size_t out_x_len);
extern int32_t wmwl_drm_lid_aggregate(uint32_t known_mask, uint32_t closed_mask);
extern int32_t wmwl_drm_connector_name(uint32_t type, uint32_t id, uint8_t *out, size_t cap);
extern uint32_t wmwl_drm_connector_internal(uint32_t type);
extern uint32_t wmwl_drm_card_name(const uint8_t *name, size_t len);
extern uint32_t wmwl_drm_sort_paths(uint8_t *paths, size_t paths_len,
                                    uint32_t stride, uint32_t count);

static void drm_install_default_hooks(void) {
    if (g_wmwl_drm_assign_crtcs == NULL) g_wmwl_drm_assign_crtcs = wmwl_drm_assign_crtcs;
    if (g_wmwl_drm_best_mode == NULL) g_wmwl_drm_best_mode = wmwl_drm_best_mode;
    if (g_wmwl_drm_relayout == NULL) g_wmwl_drm_relayout = wmwl_drm_relayout;
    if (g_wmwl_drm_lid_aggregate == NULL) g_wmwl_drm_lid_aggregate = wmwl_drm_lid_aggregate;
    if (g_wmwl_drm_connector_name == NULL) g_wmwl_drm_connector_name = wmwl_drm_connector_name;
    if (g_wmwl_drm_connector_internal == NULL) g_wmwl_drm_connector_internal = wmwl_drm_connector_internal;
    if (g_wmwl_drm_card_name == NULL) g_wmwl_drm_card_name = wmwl_drm_card_name;
    if (g_wmwl_drm_sort_paths == NULL) g_wmwl_drm_sort_paths = wmwl_drm_sort_paths;
}

static WmDrm *drm_of(uint64_t handle) {
    /* The DRM and Wayland services share one session handle. */
    if (handle != host_handle()) return NULL;
    if (g_test_drm_active) return &g_test_drm;
    return g_drm.open ? &g_drm : NULL;
}

static void drm_mark_all(WmDrm *d) {
    for (int i = 0; i < d->out_count; i++) d->outs[i].dirty = 1;
    mark_dirty(&g_host);
}

/* --- session event queue ------------------------------------------------- */

static void drm_push_session_event(WmDrm *d, uint32_t kind) {
    /* Seat callbacks already performed the suspend/resume. Blood only
     * needs the final ownership and whether connectors changed. */
    if (kind == WMDRM_SESSION_EVENT_HOTPLUG) d->hotplug_pending = 1;
    else d->seat_event = kind;
}

/* Coalesce device and connector changes across the seat. The Blood session
 * state machine defers reprobes while another VT owns the seat. */
static int drm_hotplug_dispatch(int fd, uint32_t mask, void *data) {
    (void)fd;
    WmDrm *d = data;
    if (!(mask & WL_EVENT_READABLE)) return 0;
    int changed = 0;
    struct udev_device *device;
    while ((device = udev_monitor_receive_device(d->monitor)) != NULL) {
        const char *node = udev_device_get_devnode(device);
        const char *hotplug = udev_device_get_property_value(device, "HOTPLUG");
        const char *action = udev_device_get_action(device);
        if (hotplug && !strcmp(hotplug, "1")) changed = 1;
        if (node && action && !strncmp(node, "/dev/dri/card", 13)) {
            if (!strcmp(action, "add") || !strcmp(action, "remove")) changed = 1;
            if (!strcmp(action, "remove"))
                for (int i = 0; i < d->card_count; ++i)
                    if (!strcmp(node, d->cards[i].path)) d->cards[i].removed = 1;
        }
        udev_device_unref(device);
    }
    if (changed) drm_push_session_event(d, WMDRM_SESSION_EVENT_HOTPLUG);
    return 0;
}

static void drm_watch_connectors(WmDrm *d) {
    d->monitor = udev_monitor_new_from_netlink(d->udev, "udev");
    if (!d->monitor) return;
    if (udev_monitor_filter_add_match_subsystem_devtype(d->monitor, "drm", NULL) < 0 ||
        udev_monitor_enable_receiving(d->monitor) < 0) return;
    d->monitor_source = wl_event_loop_add_fd(g_host.loop, udev_monitor_get_fd(d->monitor),
                                             WL_EVENT_READABLE, drm_hotplug_dispatch, d);
}

/* --- libseat session callbacks (VT switching) ---------------------------- */

static void drm_restore_outputs(WmDrm *d);

static void drm_seat_enable(struct libseat *seat, void *data) {
    (void)seat;
    WmDrm *d = data;
    d->session_active = 1;
    if (d->li != NULL) libinput_resume(d->li);
    /* Master was re-acquired: re-commit every output that has a buffer, then
     * repaint. The Blood session state machine marks the repaint. */
    drm_restore_outputs(d);
    drm_lease_refresh();
    drm_push_session_event(d, WMDRM_SESSION_EVENT_RESUME);
}

static void drm_send_modifiers(WmwlHost *h);

/* Finish local buffer ownership even when losing DRM master suppresses
 * the event. A late callback cannot match the retired cookie. */
static void drm_retire_flip(WmDrmOut *o) {
    if (!o->flip_cookie) return;
    if (o->front) gbm_surface_release_buffer(o->gbm, o->front);
    o->front = o->pending;
    o->pending = NULL;
    o->flip_cookie = 0;
}

/* Balance XKB presses and deferred client verdicts before libinput
 * suspends. Their physical releases may happen on a different VT. */
static void drm_release_keys(WmDrm *d, WmwlHost *h) {
    shortcut_cancel(h);
    for (uint32_t code = 0; code < WM_KEY_STATE_CAP; ++code) {
        if (!d->held_keys[code]) continue;
        d->held_keys[code] = 0;
        host_key(h, code, 0);
    }
    if (h->xkb_state) {
        xkb_state_update_mask(h->xkb_state, 0, 0, h->mods_locked, 0, 0, h->mods_group);
        drm_send_modifiers(h);
    }
}

static void drm_seat_disable(struct libseat *seat, void *data) {
    WmDrm *d = data;
    drm_lease_finish_all();
    d->session_active = 0;
    drm_lease_refresh();
    drm_release_keys(d, &g_host);
    if (d->li != NULL) libinput_suspend(d->li);
    for (int i = 0; i < d->out_count; i++) {
        drm_retire_flip(&d->outs[i]);
        d->outs[i].dirty = 1;
    }
    drm_push_session_event(d, WMDRM_SESSION_EVENT_PAUSE);
    if (libseat_disable_seat(seat) < 0) perror("instantwm: disable seat");
}

static const struct libseat_seat_listener drm_seat_listener = {
    .enable_seat = drm_seat_enable,
    .disable_seat = drm_seat_disable,
};

static int drm_seat_dispatch(int fd, uint32_t mask, void *data) {
    (void)fd;
    (void)mask;
    WmDrm *d = data;
    if (libseat_dispatch(d->seat, 0) < 0) {
        fprintf(stderr, "instantwm: libseat dispatch failed\n");
    }
    return 0;
}

/* --- device tracking (seat-owned fds) ------------------------------------ */

static void drm_track_dev(WmDrm *d, int fd, int device_id) {
    if ((size_t)d->dev_count >= sizeof d->devs / sizeof d->devs[0]) return;
    d->devs[d->dev_count].fd = fd;
    d->devs[d->dev_count].device_id = device_id;
    d->dev_count++;
}

static int drm_dev_index(WmDrm *d, int fd) {
    for (int i = 0; i < d->dev_count; i++) {
        if (d->devs[i].fd == fd) return i;
    }
    return -1;
}

static void drm_untrack_dev(WmDrm *d, int fd) {
    int i = drm_dev_index(d, fd);
    if (i < 0) return;
    d->devs[i] = d->devs[d->dev_count - 1];
    d->dev_count--;
}

/* Open /dev/dri/cardN through the seat (the seat grants DRM master on the VT). */
static int drm_open_node(WmDrm *d, const char *path) {
    if ((size_t)d->dev_count >= sizeof d->devs / sizeof d->devs[0]) return -1;
    int fd = -1;
    int id = libseat_open_device(d->seat, path, &fd);
    if (id < 0 || fd < 0) return -1;
    drm_track_dev(d, fd, id);
    return fd;
}

static void drm_close_node(WmDrm *d, int fd) {
    int i = drm_dev_index(d, fd);
    if (i < 0) return;
    int id = d->devs[i].device_id;
    drm_untrack_dev(d, fd);
    /* libseat releases the seat-side device ID. Its caller owns the fd. */
    if (d->seat != NULL) libseat_close_device(d->seat, id);
    close(fd);
}

/* --- lid switch helpers -------------------------------------------------- */

static int32_t drm_lid_aggregate_ref(uint32_t known_mask, uint32_t closed_mask) {
    if (known_mask == 0u) return -1;
    return (closed_mask & known_mask) != 0u ? 1 : 0;
}

static int32_t drm_lid_aggregate_check(int use_hook, uint32_t known_mask, uint32_t closed_mask) {
    if (use_hook && g_wmwl_drm_lid_aggregate != NULL) {
        int32_t v = g_wmwl_drm_lid_aggregate(known_mask, closed_mask);
        if (v >= -1 && v <= 1) return v;
    }
    return drm_lid_aggregate_ref(known_mask, closed_mask);
}

static void drm_lid_aggregate(WmDrm *d) {
    uint32_t known = 0u;
    uint32_t closed = 0u;
    for (int i = 0; i < d->lid_count && i < 32; i++) {
        if (!d->lids[i].known || d->lids[i].dev == NULL) continue;
        known |= 1u << i;
        if (d->lids[i].closed) closed |= 1u << i;
    }
    d->lid = (int)drm_lid_aggregate_check(1, known, closed);
}

static WmDrmLid *drm_lid_by_sysname(WmDrm *d, const char *sysname) {
    for (int i = 0; i < d->lid_count; i++) {
        if (strcmp(d->lids[i].sysname, sysname) == 0) return &d->lids[i];
    }
    if (d->lid_count >= WMDRM_MAX_LIDS) return NULL;
    WmDrmLid *l = &d->lids[d->lid_count++];
    memset(l, 0, sizeof *l);
    snprintf(l->sysname, sizeof l->sysname, "%s", sysname);
    return l;
}

static void drm_lid_initial(WmDrm *d, const char *sysname, int closed) {
    WmDrmLid *l = drm_lid_by_sysname(d, sysname);
    if (l == NULL) return;
    l->known = 1;
    l->closed = closed;
    drm_lid_aggregate(d);
}

static void drm_lid_device_added(WmDrm *d, struct libinput_device *dev) {
    if (!libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_SWITCH)) return;
    WmDrmLid *l = drm_lid_by_sysname(d, libinput_device_get_sysname(dev));
    if (l == NULL) return;
    l->dev = dev;
    drm_lid_aggregate(d);
}

static void drm_lid_device_removed(WmDrm *d, struct libinput_device *dev) {
    for (int i = 0; i < d->lid_count; i++) {
        if (d->lids[i].dev == dev) {
            d->lids[i].dev = NULL;
            d->lids[i].known = 0;
        }
    }
    drm_lid_aggregate(d);
}

static void drm_lid_switch(WmDrm *d, struct libinput_device *dev, int closed) {
    for (int i = 0; i < d->lid_count; i++) {
        if (d->lids[i].dev == dev) {
            d->lids[i].known = 1;
            d->lids[i].closed = closed;
        }
    }
    drm_lid_aggregate(d);
}

/* --- libinput open/close callbacks --------------------------------------- */

static int drm_li_open(const char *path, int flags, void *data) {
    (void)flags;
    WmDrm *d = data;
    if (d->seat == NULL) return -1;
    if ((size_t)d->dev_count >= sizeof d->devs / sizeof d->devs[0]) return -1;
    int fd = -1;
    int id = libseat_open_device(d->seat, path, &fd);
    if (id < 0 || fd < 0) return -1;
    drm_track_dev(d, fd, id);
    /* Snapshot the lid switch state on the descriptor libinput actually
     * opened (Rust LidAwareInputInterface::open_restricted). */
    uint8_t bits = 0;
    if (ioctl(fd, EVIOCGSW(1), &bits) >= 0) {
        const char *base = strrchr(path, '/');
        const char *name = base != NULL ? base + 1 : path;
        drm_lid_initial(d, name, (bits & 1u) != 0);
    }
    return fd;
}

static void drm_li_close(int fd, void *data) {
    WmDrm *d = data;
    drm_close_node(d, fd);
}

static const struct libinput_interface drm_li_iface = {
    .open_restricted = drm_li_open,
    .close_restricted = drm_li_close,
};

/* --- input configuration ------------------------------------------------- */

static uint32_t drm_caps_of(struct libinput_device *dev) {
    uint32_t caps = 0;
    if (libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_KEYBOARD)) caps |= WMDRM_CAP_KEYBOARD;
    if (libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_POINTER)) caps |= WMDRM_CAP_POINTER;
    if (libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_TOUCH)) caps |= WMDRM_CAP_TOUCH;
    if (libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_GESTURE)) caps |= WMDRM_CAP_GESTURE;
    if (libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_SWITCH)) caps |= WMDRM_CAP_SWITCH;
    return caps;
}


/* --- touch output mapping (Rust input/drm.rs + input/touch.rs) ----------- */

typedef struct WmDrmTouchDevice {
    const char *id;
    const char *name;
    uint32_t caps;
    const char *output_name;   /* LIBINPUT_OUTPUT_NAME via libinput */
} WmDrmTouchDevice;

typedef struct WmDrmTouchGeom {
    const char *name;
    int32_t x, y;
    double w, h;               /* transformed logical size */
    int32_t transform;
} WmDrmTouchGeom;

static const char *drm_touch_type_key(uint32_t caps) {
    if (caps & WMDRM_CAP_GESTURE) return "type:touchpad";
    if (caps & WMDRM_CAP_TOUCH) return "type:touch";
    if (caps & WMDRM_CAP_POINTER) return "type:pointer";
    return "type:keyboard";
}

static const char *drm_touch_find_rule(const WmDrmTouchConfig *cfg,
                                       const WmDrmTouchDevice *dev) {
    const char *keys[4] = {
        dev->id != NULL ? dev->id : "",
        dev->name != NULL ? dev->name : "",
        drm_touch_type_key(dev->caps),
        "*",
    };
    for (int k = 0; k < 4; k++) {
        for (int i = 0; i < cfg->rule_count; i++) {
            if (strcmp(cfg->rules[i].key, keys[k]) == 0) {
                return cfg->rules[i].target;
            }
        }
    }
    return NULL;
}

static int drm_touch_commit_rules(WmDrmTouchConfig *cfg) {
    int ok = 0;
    if (cfg->stage_kind == 1 && !cfg->stage_overflow && cfg->stage_len >= cfg->stage_expected) {
        const uint8_t *buf = cfg->stage;
        size_t len = cfg->stage_expected;
        size_t pos = 0;
        uint32_t count = 0;
        if (pos + 4u <= len) {
            count = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8u)
                | ((uint32_t)buf[2] << 16u) | ((uint32_t)buf[3] << 24u);
            pos += 4u;
            if (count <= WMDRM_TOUCH_MAX_RULES) {
                WmDrmTouchRule rules[WMDRM_TOUCH_MAX_RULES];
                memset(rules, 0, sizeof rules);
                ok = 1;
                for (uint32_t i = 0; i < count && ok; i++) {
                    uint32_t key_len = 0u, target_len = 0u;
                    if (pos + 8u > len) { ok = 0; break; }
                    key_len = (uint32_t)buf[pos] | ((uint32_t)buf[pos + 1u] << 8u)
                        | ((uint32_t)buf[pos + 2u] << 16u) | ((uint32_t)buf[pos + 3u] << 24u);
                    target_len = (uint32_t)buf[pos + 4u] | ((uint32_t)buf[pos + 5u] << 8u)
                        | ((uint32_t)buf[pos + 6u] << 16u) | ((uint32_t)buf[pos + 7u] << 24u);
                    pos += 8u;
                    if (key_len >= WMDRM_TOUCH_RULE_KEY_MAX
                        || target_len >= WMDRM_TOUCH_RULE_TARGET_MAX
                        || (size_t)key_len + (size_t)target_len > len - pos) {
                        ok = 0;
                        break;
                    }
                    if (memchr(buf + pos, 0, key_len) != NULL
                        || memchr(buf + pos + key_len, 0, target_len) != NULL) {
                        ok = 0;
                        break;
                    }
                    memcpy(rules[i].key, buf + pos, key_len);
                    rules[i].key[key_len] = 0;
                    memcpy(rules[i].target, buf + pos + key_len, target_len);
                    rules[i].target[target_len] = 0;
                    pos += (size_t)key_len + (size_t)target_len;
                }
                if (ok && pos == len) {
                    memcpy(cfg->rules, rules, sizeof rules);
                    cfg->rule_count = (int)count;
                } else {
                    ok = 0;
                }
            }
        }
    }
    cfg->stage_kind = 0;
    cfg->stage_len = 0;
    cfg->stage_expected = 0;
    cfg->stage_overflow = 0;
    return ok;
}

static int drm_touch_commit_outputs(WmDrmTouchConfig *cfg) {
    int ok = 0;
    if (cfg->stage_kind == 2 && !cfg->stage_overflow && cfg->stage_len >= cfg->stage_expected) {
        const uint8_t *buf = cfg->stage;
        size_t len = cfg->stage_expected;
        size_t pos = 0;
        uint32_t count = 0;
        if (pos + 4u <= len) {
            count = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8u)
                | ((uint32_t)buf[2] << 16u) | ((uint32_t)buf[3] << 24u);
            pos += 4u;
            if (count <= WMDRM_TOUCH_MAX_OUTPUTS) {
                WmDrmTouchOutputCfg outputs[WMDRM_TOUCH_MAX_OUTPUTS];
                memset(outputs, 0, sizeof outputs);
                ok = 1;
                for (uint32_t i = 0; i < count && ok; i++) {
                    uint32_t words[8];
                    if (pos + 32u > len) { ok = 0; break; }
                    for (int w = 0; w < 8; w++) {
                        size_t at = pos + (size_t)w * 4u;
                        words[w] = (uint32_t)buf[at] | ((uint32_t)buf[at + 1u] << 8u)
                            | ((uint32_t)buf[at + 2u] << 16u) | ((uint32_t)buf[at + 3u] << 24u);
                    }
                    pos += 32u;
                    uint32_t name_len = words[0];
                    if (name_len >= WMDRM_TOUCH_OUTPUT_NAME_MAX || (size_t)name_len > len - pos) {
                        ok = 0;
                        break;
                    }
                    if (memchr(buf + pos, 0, name_len) != NULL) { ok = 0; break; }
                    memcpy(outputs[i].name, buf + pos, name_len);
                    outputs[i].name[name_len] = 0;
                    pos += (size_t)name_len;
                    outputs[i].enabled = words[1] != 0u;
                    outputs[i].x = (int32_t)words[2];
                    outputs[i].y = (int32_t)words[3];
                    outputs[i].raw_w = (int32_t)words[4];
                    outputs[i].raw_h = (int32_t)words[5];
                    int32_t transform = (int32_t)words[6];
                    outputs[i].transform = (transform >= 0 && transform <= 7) ? transform : 0;
                    uint32_t scale_milli = words[7];
                    outputs[i].scale = scale_milli > 0u ? (double)scale_milli / 1000.0 : 1.0;
                    if (!isfinite(outputs[i].scale) || outputs[i].scale <= 0.0) {
                        outputs[i].scale = 1.0;
                    }
                }
                if (ok && pos == len) {
                    memcpy(cfg->outputs, outputs, sizeof outputs);
                    cfg->output_count = (int)count;
                } else {
                    ok = 0;
                }
            }
        }
    }
    cfg->stage_kind = 0;
    cfg->stage_len = 0;
    cfg->stage_expected = 0;
    cfg->stage_overflow = 0;
    return ok;
}

static void drm_touch_stage_chunk(WmDrmTouchConfig *cfg,
                                  int32_t a0, int32_t a1, int32_t a2,
                                  int32_t a3, int32_t a4, int32_t a5) {
    if (cfg->stage_kind == 0) return;
    uint32_t words[6] = {
        (uint32_t)a0, (uint32_t)a1, (uint32_t)a2,
        (uint32_t)a3, (uint32_t)a4, (uint32_t)a5,
    };
    for (int w = 0; w < 6; w++) {
        for (int b = 0; b < 4; b++) {
            if (cfg->stage_len < sizeof cfg->stage) {
                cfg->stage[cfg->stage_len++] = (uint8_t)(words[w] >> (8 * b));
            } else {
                cfg->stage_overflow = 1;
            }
        }
    }
}

static int32_t drm_touch_stage_begin(WmDrmTouchConfig *cfg, int kind, int32_t length) {
    if (length < 0 || (size_t)length > sizeof cfg->stage) {
        cfg->stage_kind = 0;
        cfg->stage_len = 0;
        cfg->stage_expected = 0;
        cfg->stage_overflow = 1;
        return 0;
    }
    cfg->stage_len = 0;
    cfg->stage_expected = (size_t)length;
    cfg->stage_overflow = 0;
    cfg->stage_kind = kind;
    return 1;
}

/* Internal command namespace on wmwl_drm_input_config (index bit 31 set). */
static int32_t drm_touch_cfg_command(WmDrmTouchConfig *cfg, uint32_t index,
                                     int32_t a0, int32_t a1, int32_t a2,
                                     int32_t a3, int32_t a4, int32_t a5) {
    switch (index) {
    case WMDRM_CFG_CMD_RULES_BEGIN:
        return drm_touch_stage_begin(cfg, 1, a0);
    case WMDRM_CFG_CMD_RULES_CHUNK:
        if (cfg->stage_kind != 1) return 0;
        drm_touch_stage_chunk(cfg, a0, a1, a2, a3, a4, a5);
        return 1;
    case WMDRM_CFG_CMD_RULES_COMMIT:
        return drm_touch_commit_rules(cfg);
    case WMDRM_CFG_CMD_OUTPUTS_BEGIN:
        return drm_touch_stage_begin(cfg, 2, a0);
    case WMDRM_CFG_CMD_OUTPUTS_CHUNK:
        if (cfg->stage_kind != 2) return 0;
        drm_touch_stage_chunk(cfg, a0, a1, a2, a3, a4, a5);
        return 1;
    case WMDRM_CFG_CMD_OUTPUTS_COMMIT:
        return drm_touch_commit_outputs(cfg);
    default:
        return 0;
    }
}

static int drm_touch_collect_geoms(const WmDrm *d, WmDrmTouchGeom *out, int max) {
    int n = 0;
    for (int i = 0; i < d->out_count && n < max; i++) {
        const WmDrmOut *o = &d->outs[i];
        if (!o->enabled || o->mirror.enabled) continue;
        const char *name = "";
        if (o->conn_index >= 0 && o->conn_index < d->conn_count) {
            name = d->conns[o->conn_index].name;
        }
        const WmDrmTouchOutputCfg *ov = NULL;
        for (int k = 0; k < d->touch_cfg.output_count; k++) {
            if (strcmp(d->touch_cfg.outputs[k].name, name) == 0) {
                ov = &d->touch_cfg.outputs[k];
                break;
            }
        }
        if (ov != NULL && !ov->enabled) continue;
        int32_t mode_w = ov != NULL ? ov->raw_w : (int32_t)o->width;
        int32_t mode_h = ov != NULL ? ov->raw_h : (int32_t)o->height;
        if (mode_w <= 0 || mode_h <= 0) continue;
        int32_t transform = ov != NULL ? ov->transform : o->transform;
        if (transform < 0 || transform > 7) transform = 0;
        double scale = 1.0;
        if (ov != NULL) {
            scale = ov->scale;
        } else if (o->scale_milli > 0) {
            scale = (double)o->scale_milli / 1000.0;
        }
        if (!isfinite(scale) || scale <= 0.0) scale = 1.0;
        int swaps = transform == 1 || transform == 3 || transform == 5 || transform == 7;
        double transformed_w = swaps ? (double)mode_h : (double)mode_w;
        double transformed_h = swaps ? (double)mode_w : (double)mode_h;
        double lw = ceil(transformed_w / scale);
        double lh = ceil(transformed_h / scale);
        if (!isfinite(lw) || lw > 2147483647.0) lw = 2147483647.0;
        if (!isfinite(lh) || lh > 2147483647.0) lh = 2147483647.0;
        if (lw < 1.0) lw = 1.0;
        if (lh < 1.0) lh = 1.0;
        WmDrmTouchGeom *g = &out[n++];
        g->name = name;
        g->x = ov != NULL ? ov->x : o->x;
        g->y = ov != NULL ? ov->y : o->y;
        g->w = lw;
        g->h = lh;
        g->transform = transform;
    }
    return n;
}

static int drm_touch_map_one_output(const WmDrmTouchGeom *g, double nx, double ny,
                                    double *ox, double *oy) {
    if (!(g->w > 0.0) || !(g->h > 0.0)) return 0;
    int swaps = g->transform == 1 || g->transform == 3
        || g->transform == 5 || g->transform == 7;
    double untransformed_w = swaps ? g->h : g->w;
    double untransformed_h = swaps ? g->w : g->h;
    double px = nx * untransformed_w;
    double py = ny * untransformed_h;
    double tx = px, ty = py;
    switch (g->transform) {
    case 1: tx = untransformed_h - py; ty = px; break;
    case 2: tx = untransformed_w - px; ty = untransformed_h - py; break;
    case 3: tx = py; ty = untransformed_w - px; break;
    case 4: tx = untransformed_w - px; ty = py; break;
    case 5: tx = py; ty = px; break;
    case 6: tx = px; ty = untransformed_h - py; break;
    case 7: tx = untransformed_h - py; ty = untransformed_w - px; break;
    default: break;
    }
    double left = (double)g->x;
    double top = (double)g->y;
    double max_x = left + (g->w > 1.0 ? g->w - 1.0 : 0.0);
    double max_y = top + (g->h > 1.0 ? g->h - 1.0 : 0.0);
    double x = left + tx;
    double y = top + ty;
    if (x < left) x = left;
    if (x > max_x) x = max_x;
    if (y < top) y = top;
    if (y > max_y) y = max_y;
    *ox = x;
    *oy = y;
    return 1;
}

static int drm_touch_map_layout_geoms(const WmDrmTouchGeom *geoms, int n,
                                     double nx, double ny,
                                     double *ox, double *oy) {
    if (n <= 0) return 0;
    double left = (double)geoms[0].x;
    double top = (double)geoms[0].y;
    double right = left + geoms[0].w;
    double bottom = top + geoms[0].h;
    for (int i = 1; i < n; i++) {
        double l = (double)geoms[i].x;
        double t = (double)geoms[i].y;
        double r = l + geoms[i].w;
        double b = t + geoms[i].h;
        if (l < left) left = l;
        if (t < top) top = t;
        if (r > right) right = r;
        if (b > bottom) bottom = b;
    }
    if (right <= left) right = left + 1.0;
    if (bottom <= top) bottom = top + 1.0;
    double x = left + nx * (right - left);
    double y = top + ny * (bottom - top);
    double max_x = right - 1.0;
    double max_y = bottom - 1.0;
    if (max_x < left) max_x = left;
    if (max_y < top) max_y = top;
    if (x < left) x = left;
    if (x > max_x) x = max_x;
    if (y < top) y = top;
    if (y > max_y) y = max_y;
    *ox = x;
    *oy = y;
    return 1;
}

/* Resolve device -> output and map normalized [0,1] coordinates into global
 * compositor space (Rust touch_mapping_for_device + event_location). A
 * configured output that is absent/disabled falls back to automatic. */
static int drm_touch_map_point(const WmDrm *d, const WmDrmTouchDevice *dev,
                               double nx, double ny, double *ox, double *oy) {
    if (!isfinite(nx) || !isfinite(ny)) return 0;
    if (nx < 0.0) nx = 0.0;
    if (nx > 1.0) nx = 1.0;
    if (ny < 0.0) ny = 0.0;
    if (ny > 1.0) ny = 1.0;
    WmDrmTouchGeom geoms[WMDRM_MAX_OUTPUTS];
    int n = drm_touch_collect_geoms(d, geoms, WMDRM_MAX_OUTPUTS);
    if (n <= 0) return 0;
    const char *configured = drm_touch_find_rule(&d->touch_cfg, dev);
    int kind = 0; /* automatic */
    const char *target_name = NULL;
    if (configured != NULL) {
        if (strcmp(configured, "*") == 0) {
            kind = 1; /* layout */
        } else {
            kind = 2; /* output */
            target_name = configured;
        }
    } else if (dev->output_name != NULL) {
        kind = 2;
        target_name = dev->output_name;
    }
    if (kind == 1) {
        return drm_touch_map_layout_geoms(geoms, n, nx, ny, ox, oy);
    }
    if (kind == 2 && target_name != NULL) {
        for (int i = 0; i < n; i++) {
            if (strcmp(geoms[i].name, target_name) == 0) {
                return drm_touch_map_one_output(&geoms[i], nx, ny, ox, oy);
            }
        }
        /* Absent/disabled target: automatic fallback (sole output transform or
         * active layout bounds). */
    }
    if (n == 1) {
        return drm_touch_map_one_output(&geoms[0], nx, ny, ox, oy);
    }
    return drm_touch_map_layout_geoms(geoms, n, nx, ny, ox, oy);
}

static WmDrmTouchDevice drm_touch_device_of(struct libinput_device *dev) {
    WmDrmTouchDevice out;
    out.id = libinput_device_get_sysname(dev);
    out.name = libinput_device_get_name(dev);
    out.caps = drm_caps_of(dev);
    out.output_name = libinput_device_get_output_name(dev);
    return out;
}

static int drm_touch_deliver(WmDrm *d, const WmDrmTouchDevice *dev, int down,
                             int32_t slot, uint32_t time, double nx, double ny) {
    double x = 0.0, y = 0.0;
    if (!drm_touch_map_point(d, dev, nx, ny, &x, &y)) return 0;
    if (down) {
        host_touch_down(&g_host, slot, time, x, y);
    } else {
        host_touch_motion(&g_host, slot, time, x, y);
    }
    return 1;
}

/* --- DRM property helpers ------------------------------------------------ */

static uint32_t drm_prop_id(int fd, uint32_t obj, uint32_t obj_type, const char *name, uint64_t *value) {
    drmModeObjectProperties *props = drmModeObjectGetProperties(fd, obj, obj_type);
    if (props == NULL) return 0;
    uint32_t found = 0;
    for (uint32_t i = 0; i < props->count_props && found == 0; i++) {
        drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
        if (p == NULL) continue;
        if (strcmp(p->name, name) == 0) {
            found = p->prop_id;
            if (value != NULL) *value = props->prop_values[i];
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return found;
}

/* --- connector / CRTC / plane discovery ---------------------------------- */

/* The connector name table and internal-panel predicate live in Blood
 * (drm_connector_type_name / drm_connector_internal in wayland_drm.blood);
 * these fallbacks keep the host correct while the hooks are NULL. */
static const char *drm_connector_type_name_fallback(uint32_t type) {
    switch (type) {
    case DRM_MODE_CONNECTOR_VGA: return "VGA";
    case DRM_MODE_CONNECTOR_DVII: return "DVI-I";
    case DRM_MODE_CONNECTOR_DVID: return "DVI-D";
    case DRM_MODE_CONNECTOR_DVIA: return "DVI-A";
    case DRM_MODE_CONNECTOR_Composite: return "Composite";
    case DRM_MODE_CONNECTOR_LVDS: return "LVDS";
    case DRM_MODE_CONNECTOR_Component: return "Component";
    case DRM_MODE_CONNECTOR_DisplayPort: return "DP";
    case DRM_MODE_CONNECTOR_HDMIA: return "HDMI-A";
    case DRM_MODE_CONNECTOR_HDMIB: return "HDMI-B";
    case DRM_MODE_CONNECTOR_eDP: return "eDP";
    case DRM_MODE_CONNECTOR_DSI: return "DSI";
    case DRM_MODE_CONNECTOR_DPI: return "DPI";
    default: return "Unknown";
    }
}

static int drm_connector_internal_fallback(uint32_t type) {
    return type == DRM_MODE_CONNECTOR_eDP || type == DRM_MODE_CONNECTOR_LVDS
        || type == DRM_MODE_CONNECTOR_DSI;
}

static uint32_t drm_connector_internal_check(int use_hook, uint32_t type) {
    if (use_hook && g_wmwl_drm_connector_internal != NULL) {
        return g_wmwl_drm_connector_internal(type) != 0u ? 1u : 0u;
    }
    return drm_connector_internal_fallback(type) ? 1u : 0u;
}

static int32_t drm_connector_name_write(int use_hook, uint32_t type, uint32_t id,
                                        char *out, size_t cap) {
    if (out == NULL || cap == 0u) return -1;
    if (use_hook && g_wmwl_drm_connector_name != NULL) {
        int32_t n = g_wmwl_drm_connector_name(type, id, (uint8_t *)out, cap - 1u);
        if (n >= 0) {
            if ((size_t)n >= cap) n = (int32_t)(cap - 1u);
            out[n] = 0;
            return n;
        }
    }
    int n = snprintf(out, cap, "%s-%u", drm_connector_type_name_fallback(type), id);
    if (n < 0) n = 0;
    if ((size_t)n >= cap) n = (int32_t)(cap - 1u);
    return (int32_t)n;
}

static int32_t drm_best_mode_ref(const WmDrmModeInfo *modes, size_t count) {
    if (modes == NULL || count == 0u) return -1;
    size_t best = 0u;
    for (size_t i = 1u; i < count; i++) {
        const WmDrmModeInfo *a = &modes[i];
        const WmDrmModeInfo *b = &modes[best];
        int ap = a->preferred != 0u;
        int bp = b->preferred != 0u;
        unsigned long long aa = (unsigned long long)a->width * (unsigned long long)a->height;
        unsigned long long ba = (unsigned long long)b->width * (unsigned long long)b->height;
        if (ap > bp || (ap == bp && (aa > ba || (aa == ba && a->refresh_mhz > b->refresh_mhz)))) best = i;
    }
    return (int32_t)best;
}

static int32_t drm_best_mode_apply(int use_hook, const WmDrmModeInfo *modes, size_t count) {
    if (modes == NULL || count == 0u) return -1;
    if (use_hook && g_wmwl_drm_best_mode != NULL) {
        int32_t idx = g_wmwl_drm_best_mode(modes, count);
        if (idx >= 0 && (size_t)idx < count) return idx;
    }
    return drm_best_mode_ref(modes, count);
}

static int drm_best_mode_index(const WmDrmConn *c) {
    WmDrmModeInfo modes[WMDRM_MAX_MODES];
    int count = c->mode_count;
    if (count < 0) count = 0;
    if (count > WMDRM_MAX_MODES) count = WMDRM_MAX_MODES;
    for (int i = 0; i < count; i++) {
        const drmModeModeInfo *m = &c->modes[i];
        modes[i].width = (uint32_t)m->hdisplay;
        modes[i].height = (uint32_t)m->vdisplay;
        modes[i].refresh_mhz = (uint32_t)m->vrefresh * 1000u;
        modes[i].preferred = (m->type & DRM_MODE_TYPE_PREFERRED) != 0 ? 1u : 0u;
        modes[i].index = (uint32_t)i;
        modes[i].pad = 0u;
    }
    return (int)drm_best_mode_apply(1, modes, (size_t)count);
}

/* Breadth-first augmenting path from start, mirroring drm_augment in
 * wayland_drm.blood. Iterative and bounded by the head/CRTC tables. */
static void drm_match_augment(int start,
                              const uint32_t cand[WMDRM_MAX_OUTPUTS][WMDRM_MAX_CRTCS],
                              const int cand_n[WMDRM_MAX_OUTPUTS],
                              int assigned[WMDRM_MAX_OUTPUTS],
                              uint32_t head_count) {
    int parent[WMDRM_MAX_OUTPUTS];
    int via[WMDRM_MAX_OUTPUTS];
    uint8_t visited[WMDRM_MAX_CRTCS];
    int queue[WMDRM_MAX_OUTPUTS];
    for (uint32_t i = 0u; i < head_count; i++) { parent[i] = -1; via[i] = -1; }
    memset(visited, 0, sizeof visited);
    int qh = 0, qt = 0;
    queue[qt++] = start;
    int found_head = -1, found_res = -1;
    while (qh < qt && found_head < 0) {
        int h = queue[qh++];
        for (int k = 0; k < cand_n[h]; k++) {
            int r = (int)cand[h][k];
            if (visited[r]) continue;
            visited[r] = 1u;
            int owner = -1;
            for (uint32_t j = 0u; j < head_count; j++) {
                if (assigned[j] == r) { owner = (int)j; break; }
            }
            if (owner < 0) {
                found_head = h;
                found_res = r;
                break;
            }
            if (owner != start && parent[owner] < 0) {
                parent[owner] = h;
                via[owner] = r;
                queue[qt++] = owner;
            }
        }
    }
    if (found_head < 0) return;
    int cur = found_head;
    int res = found_res;
    for (;;) {
        assigned[cur] = res;
        if (parent[cur] < 0) break;
        int next_res = via[cur];
        cur = parent[cur];
        res = next_res;
    }
}

/* C fallback for connector -> CRTC maximum matching, keeping previous
 * assignments when they are still valid. The live path asks Blood
 * (drm_assign_crtcs in wayland_drm.blood); this fallback mirrors it BFS for
 * BFS so both produce the same preferred-preserving assignment. */
static void drm_match_crtcs_ref(uint32_t crtc_count, uint32_t head_count,
                                const uint32_t *cand_masks,
                                const int32_t *preferred,
                                int32_t *out) {
    if (head_count > WMDRM_MAX_OUTPUTS) head_count = WMDRM_MAX_OUTPUTS;
    if (crtc_count > WMDRM_MAX_CRTCS) crtc_count = WMDRM_MAX_CRTCS;
    uint32_t cand[WMDRM_MAX_OUTPUTS][WMDRM_MAX_CRTCS];
    int cand_n[WMDRM_MAX_OUTPUTS];
    int assigned[WMDRM_MAX_OUTPUTS];
    for (uint32_t i = 0u; i < head_count; i++) {
        cand_n[i] = 0;
        assigned[i] = -1;
        for (uint32_t k = 0u; k < crtc_count && cand_n[i] < WMDRM_MAX_CRTCS; k++) {
            if ((cand_masks[i] & (1u << k)) != 0u) {
                cand[i][cand_n[i]++] = (int)k;
            }
        }
    }
    /* Keep an existing compatible assignment first. */
    for (uint32_t i = 0u; i < head_count; i++) {
        int old = preferred[i];
        if (old < 0 || (uint32_t)old >= crtc_count) continue;
        int valid = 0;
        for (int k = 0; k < cand_n[i]; k++) if ((int)cand[i][k] == old) valid = 1;
        if (!valid) continue;
        int taken = 0;
        for (uint32_t j = 0u; j < head_count; j++) if (assigned[j] == old) taken = 1;
        if (!taken) assigned[i] = old;
    }
    for (uint32_t i = 0u; i < head_count; i++) {
        if (assigned[i] >= 0) continue;
        drm_match_augment((int)i, cand, cand_n, assigned, head_count);
    }
    for (uint32_t i = 0u; i < head_count; i++) out[i] = assigned[i];
}

static uint32_t drm_match_crtcs_apply(int use_hook, uint32_t crtc_count, uint32_t head_count,
                                      const uint32_t *cand_masks, size_t cand_masks_len,
                                      const int32_t *preferred, size_t preferred_len,
                                      int32_t *out, size_t out_len) {
    if (head_count > cand_masks_len) head_count = (uint32_t)cand_masks_len;
    if (head_count > preferred_len) head_count = (uint32_t)preferred_len;
    if (head_count > out_len) head_count = (uint32_t)out_len;
    if (head_count > WMDRM_MAX_OUTPUTS) head_count = WMDRM_MAX_OUTPUTS;
    if (crtc_count > WMDRM_MAX_CRTCS) crtc_count = WMDRM_MAX_CRTCS;
    if (head_count == 0u) return 0u;
    if (use_hook && g_wmwl_drm_assign_crtcs != NULL) {
        uint32_t got = g_wmwl_drm_assign_crtcs(crtc_count, cand_masks, (size_t)head_count,
                                               preferred, (size_t)head_count,
                                               out, (size_t)head_count);
        int ok = got == head_count;
        for (uint32_t i = 0u; ok && i < head_count; i++) {
            if (out[i] < -1 || out[i] >= (int32_t)crtc_count) ok = 0;
        }
        if (ok) return got;
    }
    drm_match_crtcs_ref(crtc_count, head_count, cand_masks, preferred, out);
    return head_count;
}

/* Primary planes also form a one-to-one matching. Prefer live KMS
 * bindings and let the same Blood matcher handle overlapping masks. */
static int drm_discover_planes(WmDrm *d) {
    drmModePlaneRes *pres = drmModeGetPlaneResources(d->drm_fd);
    if (!pres) return 0;
    uint32_t ids[WMDRM_MAX_OUTPUTS], masks[WMDRM_MAX_OUTPUTS];
    int32_t preferred[WMDRM_MAX_OUTPUTS], assigned[WMDRM_MAX_OUTPUTS];
    uint32_t count = 0;
    for (uint32_t i = 0; i < pres->count_planes; ++i) {
        drmModePlane *plane = drmModeGetPlane(d->drm_fd, pres->planes[i]);
        if (!plane) { drmModeFreePlaneResources(pres); return 0; }
        uint64_t type = 0;
        uint32_t property = drm_prop_id(d->drm_fd, plane->plane_id, DRM_MODE_OBJECT_PLANE, "type", &type);
        if (property && type == DRM_PLANE_TYPE_PRIMARY) {
            if (count < WMDRM_MAX_OUTPUTS) {
                ids[count] = plane->plane_id;
                masks[count] = plane->possible_crtcs;
                preferred[count] = -1;
                for (int k = 0; k < d->crtc_count; ++k)
                    if (d->crtcs[k].id == plane->crtc_id) preferred[count] = k;
                ++count;
            }
        } else if (property) {
            uint32_t p_crtc = drm_prop_id(d->drm_fd, plane->plane_id,
                                          DRM_MODE_OBJECT_PLANE, "CRTC_ID", NULL);
            uint32_t p_fb = drm_prop_id(d->drm_fd, plane->plane_id,
                                        DRM_MODE_OBJECT_PLANE, "FB_ID", NULL);
            if (p_crtc != 0 && p_fb != 0) {
                for (int k = 0; k < d->crtc_count; ++k) {
                    WmDrmCrtc *c = &d->crtcs[k];
                    if (c->index >= 32u ||
                        (plane->possible_crtcs & (1u << c->index)) == 0u) continue;
                    if (c->extra_plane_count < WMDRM_MAX_EXTRA_PLANES) {
                        c->extra_planes[c->extra_plane_count++] = (WmDrmPlaneReset) {
                            .id = plane->plane_id,
                            .fb_prop = p_fb,
                            .crtc_prop = p_crtc,
                        };
                    }
                }
            }
        }
        drmModeFreePlane(plane);
    }
    drmModeFreePlaneResources(pres);
    drm_match_crtcs_apply(1, d->crtc_count, count, masks, count, preferred, count, assigned, count);
    for (uint32_t i = 0; i < count; ++i) {
        if (assigned[i] < 0) continue;
        WmDrmCrtc *c = &d->crtcs[assigned[i]];
        c->plane_id = ids[i];
        c->p_fb = drm_prop_id(d->drm_fd, ids[i], DRM_MODE_OBJECT_PLANE, "FB_ID", NULL);
        c->p_crtc = drm_prop_id(d->drm_fd, ids[i], DRM_MODE_OBJECT_PLANE, "CRTC_ID", NULL);
        c->p_src_x = drm_prop_id(d->drm_fd, ids[i], DRM_MODE_OBJECT_PLANE, "SRC_X", NULL);
        c->p_src_y = drm_prop_id(d->drm_fd, ids[i], DRM_MODE_OBJECT_PLANE, "SRC_Y", NULL);
        c->p_src_w = drm_prop_id(d->drm_fd, ids[i], DRM_MODE_OBJECT_PLANE, "SRC_W", NULL);
        c->p_src_h = drm_prop_id(d->drm_fd, ids[i], DRM_MODE_OBJECT_PLANE, "SRC_H", NULL);
        c->p_crtc_x = drm_prop_id(d->drm_fd, ids[i], DRM_MODE_OBJECT_PLANE, "CRTC_X", NULL);
        c->p_crtc_y = drm_prop_id(d->drm_fd, ids[i], DRM_MODE_OBJECT_PLANE, "CRTC_Y", NULL);
        c->p_crtc_w = drm_prop_id(d->drm_fd, ids[i], DRM_MODE_OBJECT_PLANE, "CRTC_W", NULL);
        c->p_crtc_h = drm_prop_id(d->drm_fd, ids[i], DRM_MODE_OBJECT_PLANE, "CRTC_H", NULL);
    }
    return 1;
}

/* Maximum matching between connectors and CRTCs, keeping previous
 * assignments when they are still valid. Blood owns the decision through
 * g_wmwl_drm_assign_crtcs (drm_assign_crtcs); the C fallback stays here. */
static void drm_match_crtcs(WmDrm *d) {
    uint32_t cand_masks[WMDRM_MAX_OUTPUTS];
    int32_t preferred[WMDRM_MAX_OUTPUTS];
    int32_t out[WMDRM_MAX_OUTPUTS];
    for (int i = 0; i < d->conn_count; i++) {
        uint32_t mask = 0u;
        for (int k = 0; k < d->crtc_count; k++) {
            if ((d->legacy || d->crtcs[k].plane_id) && (d->conns[i].possible_crtcs & (1u << d->crtcs[k].index)) != 0u) {
                mask |= 1u << k;
            }
        }
        cand_masks[i] = mask;
        preferred[i] = d->conns[i].crtc_index;
    }
    (void)drm_match_crtcs_apply(1, (uint32_t)d->crtc_count, (uint32_t)d->conn_count,
                                cand_masks, (size_t)d->conn_count,
                                preferred, (size_t)d->conn_count,
                                out, (size_t)d->conn_count);
    for (int i = 0; i < d->conn_count; i++) d->conns[i].crtc_index = out[i];
}

enum { DRM_LOCAL, DRM_PRIME, DRM_COPY };
extern uint32_t wmwl_drm_transfer_route(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
extern uint32_t wmwl_drm_same_head(int32_t, int32_t, uint32_t, uint32_t);

static int drm_previous_controller(const WmDrm *old, const WmDrm *next, uint32_t connector) {
    for (int i = 0; old && i < old->out_count; ++i) {
        const WmDrmOut *output = &old->outs[i];
        if (!wmwl_drm_same_head(next->drm_fd, output->fd, connector,
                                 old->conns[output->conn_index].id)) continue;
        uint32_t id = old->crtcs[output->crtc_index].id;
        for (int k = 0; k < next->crtc_count; ++k)
            if (next->crtcs[k].id == id) return k;
    }
    return -1;
}

static int drm_discover(WmDrm *d, const WmDrm *old) {
    drmModeRes *res = drmModeGetResources(d->drm_fd);
    if (res == NULL) return 0;

    d->crtc_count = 0;
    for (int i = 0; i < res->count_crtcs && d->crtc_count < WMDRM_MAX_CRTCS; i++) {
        WmDrmCrtc *c = &d->crtcs[d->crtc_count++];
        memset(c, 0, sizeof *c);
        c->id = res->crtcs[i];
        c->index = (uint32_t)i;
        c->mode_prop = drm_prop_id(d->drm_fd, c->id, DRM_MODE_OBJECT_CRTC, "MODE_ID", NULL);
        c->active_prop = drm_prop_id(d->drm_fd, c->id, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL);
    }

    d->conn_count = 0;
    for (int i = 0; i < res->count_connectors && d->conn_count < WMDRM_MAX_OUTPUTS; i++) {
        drmModeConnector *conn = drmModeGetConnector(d->drm_fd, res->connectors[i]);
        if (conn == NULL) { drmModeFreeResources(res); return 0; }
        /* Only a connected connector with modes is a usable head (Rust
         * is_usable_connector: Unknown is not evidence of a live sink). */
        if (conn->connection != DRM_MODE_CONNECTED || conn->count_modes == 0) {
            drmModeFreeConnector(conn);
            continue;
        }
        WmDrmConn *c = &d->conns[d->conn_count];
        memset(c, 0, sizeof *c);
        c->fd = d->drm_fd;
        c->legacy = d->legacy;
        c->id = conn->connector_id;
        uint64_t non_desktop = 0;
        drm_prop_id(d->drm_fd, c->id, DRM_MODE_OBJECT_CONNECTOR, "non-desktop", &non_desktop);
        c->non_desktop = non_desktop != 0;
        c->internal = (int)drm_connector_internal_check(1, conn->connector_type);
        c->mode_count = conn->count_modes > WMDRM_MAX_MODES ? WMDRM_MAX_MODES : conn->count_modes;
        for (int m = 0; m < c->mode_count; m++) c->modes[m] = conn->modes[m];
        c->mode_index = drm_best_mode_index(c);
        c->crtc_index = -1;
        for (int e = 0; e < conn->count_encoders; e++) {
            drmModeEncoder *enc = drmModeGetEncoder(d->drm_fd, conn->encoders[e]);
            if (enc == NULL) { drmModeFreeConnector(conn); drmModeFreeResources(res); return 0; }
            c->possible_crtcs |= enc->possible_crtcs;
            drmModeFreeEncoder(enc);
        }
        c->crtc_prop = drm_prop_id(d->drm_fd, c->id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", NULL);
        (void)drm_connector_name_write(1, conn->connector_type, conn->connector_type_id,
                                       c->name, sizeof c->name);
        if (!c->non_desktop) c->crtc_index = drm_previous_controller(old, d, c->id);
        d->conn_count++;
        drmModeFreeConnector(conn);
    }

    /* Keep desktop heads first when fewer controllers than connectors exist. */
    for (int i = 1; i < d->conn_count; i++) {
        for (int j = i; j > 0 && !d->conns[j].non_desktop && d->conns[j-1].non_desktop; --j) {
            WmDrmConn swap = d->conns[j-1];
            d->conns[j-1] = d->conns[j];
            d->conns[j] = swap;
        }
    }
    drmModeFreeResources(res);
    if (!d->legacy && !drm_discover_planes(d)) return 0;
    drm_match_crtcs(d);
    return 1; /* A successful probe may have no connected outputs. */
}

/* Take ownership of a newly acquired DRM card by resetting all connectors,
 * CRTCs and planes to a known-off state before userspace policy runs. A
 * previous master (the display manager or another VT's compositor) can leave
 * connectors bound, CRTCs active and cursor/overlay planes enabled; those
 * planes stay above our primary plane forever and cause a second cursor. */
static int drm_reset_state(WmDrm *d) {
    if (d->legacy) {
        drmModeRes *res = drmModeGetResources(d->drm_fd);
        if (res == NULL) return 0;
        int ok = 1;
        for (int i = 0; i < res->count_crtcs; i++) {
            (void)drmModeSetCursor(d->drm_fd, res->crtcs[i], 0, 0, 0);
            if (drmModeSetCrtc(d->drm_fd, res->crtcs[i], 0, 0, 0, NULL, 0, NULL) != 0)
                ok = 0;
        }
        drmModeFreeResources(res);
        return ok;
    }
    drmModeRes *res = drmModeGetResources(d->drm_fd);
    if (res == NULL) return 0;
    drmModePlaneRes *pres = drmModeGetPlaneResources(d->drm_fd);
    if (pres == NULL) { drmModeFreeResources(res); return 0; }
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    if (req == NULL) {
        drmModeFreePlaneResources(pres);
        drmModeFreeResources(res);
        return 0;
    }
    int ok = 1;
    for (int i = 0; i < res->count_connectors; i++) {
        uint32_t crtc_prop = drm_prop_id(d->drm_fd, res->connectors[i],
                                         DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", NULL);
        if (crtc_prop != 0)
            ok &= drmModeAtomicAddProperty(req, res->connectors[i], crtc_prop, 0) >= 0;
    }
    for (uint32_t i = 0; i < pres->count_planes; i++) {
        uint32_t plane = pres->planes[i];
        uint32_t crtc_prop = drm_prop_id(d->drm_fd, plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID", NULL);
        uint32_t fb_prop = drm_prop_id(d->drm_fd, plane, DRM_MODE_OBJECT_PLANE, "FB_ID", NULL);
        if (crtc_prop != 0)
            ok &= drmModeAtomicAddProperty(req, plane, crtc_prop, 0) >= 0;
        if (fb_prop != 0)
            ok &= drmModeAtomicAddProperty(req, plane, fb_prop, 0) >= 0;
    }
    for (int i = 0; i < res->count_crtcs; i++) {
        uint32_t mode_prop = drm_prop_id(d->drm_fd, res->crtcs[i],
                                         DRM_MODE_OBJECT_CRTC, "MODE_ID", NULL);
        uint32_t active_prop = drm_prop_id(d->drm_fd, res->crtcs[i],
                                           DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL);
        if (active_prop != 0)
            ok &= drmModeAtomicAddProperty(req, res->crtcs[i], active_prop, 0) >= 0;
        if (mode_prop != 0)
            ok &= drmModeAtomicAddProperty(req, res->crtcs[i], mode_prop, 0) >= 0;
    }
    int ret = ok ? drmModeAtomicCommit(d->drm_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) : -1;
    drmModeAtomicFree(req);
    drmModeFreePlaneResources(pres);
    drmModeFreeResources(res);
    return ret == 0;
}

/* --- output surfaces ----------------------------------------------------- */

static uint64_t drm_relayout_ref(const WmDrmRelayoutInput *in, size_t count,
                                 int32_t *out_x, size_t out_x_len) {
    int32_t x = 0;
    int32_t maxh = 0;
    size_t n = count < out_x_len ? count : out_x_len;
    for (size_t i = 0u; i < n; i++) {
        if (out_x != NULL) out_x[i] = x;
        if (in == NULL || in[i].enabled == 0u) continue;
        x += in[i].width;
        if (in[i].height > maxh) maxh = in[i].height;
    }
    int32_t w = x > 0 ? x : 1280;
    int32_t h = maxh > 0 ? maxh : 720;
    return ((uint64_t)(uint32_t)w << 32) | (uint64_t)(uint32_t)h;
}

static uint64_t drm_relayout_apply(int use_hook, const WmDrmRelayoutInput *in,
                                   size_t count, int32_t *out_x, size_t out_x_len) {
    if (count > out_x_len) count = out_x_len;
    if (count > 0u && (in == NULL || out_x == NULL)) return 0u;
    if (use_hook && g_wmwl_drm_relayout != NULL) {
        uint64_t packed = g_wmwl_drm_relayout(in, count, out_x, count);
        uint32_t w = (uint32_t)(packed >> 32);
        uint32_t h = (uint32_t)(packed & 0xFFFFFFFFu);
        if (w > 0u && h > 0u) return packed;
    }
    return drm_relayout_ref(in, count, out_x, count);
}

static void drm_relayout(WmDrm *d) {
    WmDrmRelayoutInput inputs[WMDRM_MAX_OUTPUTS];
    int32_t out_x[WMDRM_MAX_OUTPUTS];
    for (int i = 0; i < d->out_count && i < WMDRM_MAX_OUTPUTS; i++) {
        WmDrmOut *o = &d->outs[i];
        inputs[i] = (WmDrmRelayoutInput) {
            o->enabled ? 1u : 0u, (int32_t)o->width, (int32_t)o->height, 0
        };
    }
    uint64_t packed = drm_relayout_apply(1, inputs, (size_t)d->out_count,
                                         out_x, (size_t)d->out_count);
    for (int i = 0; i < d->out_count && i < WMDRM_MAX_OUTPUTS; i++) {
        d->outs[i].x = out_x[i];
        d->outs[i].y = 0;
    }
    d->min_x = d->min_y = 0;
    d->width = (int32_t)(packed >> 32);
    d->height = (int32_t)(packed & 0xFFFFFFFFu);
    g_host.width = d->width;
    g_host.height = d->height;
}

/* A copy head owns two local dumb buffers. A blocking commit releases the
 * previous one before its next write, even on drivers without flip events. */
static void drm_copy_destroy(int fd, WmDrmCopy *copy) {
    if (copy->pixels) munmap(copy->pixels, copy->size);
    if (copy->fb) drmModeRmFB(fd, copy->fb);
    if (copy->handle) {
        struct drm_mode_destroy_dumb destroy = { .handle = copy->handle };
        drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    }
    *copy = (WmDrmCopy){0};
}

static int drm_copy_allocate(WmDrmOut *o, WmDrmCopy *copy) {
    struct drm_mode_create_dumb create = { .width = o->width, .height = o->height, .bpp = 32 };
    if (drmIoctl(o->fd, DRM_IOCTL_MODE_CREATE_DUMB, &create)) return 0;
    copy->handle = create.handle;
    copy->pitch = create.pitch;
    copy->size = create.size;
    struct drm_mode_map_dumb map = { .handle = create.handle };
    if (create.size > SIZE_MAX || create.pitch < (uint64_t)o->width * 4 ||
        create.size < (uint64_t)create.pitch * o->height ||
        drmModeAddFB(o->fd, o->width, o->height, 24, 32, create.pitch, create.handle, &copy->fb) ||
        drmIoctl(o->fd, DRM_IOCTL_MODE_MAP_DUMB, &map)) goto fail;
    void *pixels = mmap(NULL, copy->size, PROT_READ | PROT_WRITE, MAP_SHARED, o->fd, map.offset);
    if (pixels == MAP_FAILED) goto fail;
    copy->pixels = pixels;
    return 1;
fail:
    drm_copy_destroy(o->fd, copy);
    return 0;
}

/* GLES reads RGBA from the bottom. KMS XRGB8888 starts at the top and
 * the destination pitch can include padding. */
static void drm_copy_pixels(WmDrmCopy *copy, const uint8_t *rgba, uint32_t width, uint32_t height) {
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t *dst = (uint8_t *)copy->pixels + (size_t)y * copy->pitch;
        const uint8_t *src = rgba + (size_t)(height - 1 - y) * width * 4;
        for (uint32_t x = 0; x < width; ++x, src += 4, dst += 4) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = 255;
        }
    }
}

static void drm_release_scanout(WmDrm *d, WmDrmOut *o) {
    for (int i = 0; i < 2; ++i) drm_copy_destroy(o->fd, &o->copies[i]);
    free(o->readback);
    o->readback = NULL;
    WmwlHost *h = &g_host;
    for (int i = 0; i < d->fb_count;) {
        if (d->fbs[i].owner != o->gbm) { i++; continue; }
        drmModeRmFB(d->fbs[i].fd, d->fbs[i].fb);
        d->fbs[i] = d->fbs[--d->fb_count];
    }
    if (o->pending != NULL) { gbm_surface_release_buffer(o->gbm, o->pending); o->pending = NULL; }
    if (o->front != NULL) { gbm_surface_release_buffer(o->gbm, o->front); o->front = NULL; }
    if (o->egl != EGL_NO_SURFACE) {
        if (h->egl_surface == o->egl) h->egl_surface = EGL_NO_SURFACE;
        eglDestroySurface(d->egl_display, o->egl);
        o->egl = EGL_NO_SURFACE;
    }
    if (o->gbm != NULL) { gbm_surface_destroy(o->gbm); o->gbm = NULL; }
    if (o->mode_blob != 0) { drmModeDestroyPropertyBlob(o->fd, o->mode_blob); o->mode_blob = 0; }
}

static void drm_retire_outputs(WmDrm *d, uint32_t keep) {
    for (int i = 0; i < d->out_count; i++) {
        WmDrmOut *o = &d->outs[i];
        if (!o->in_use || (keep & (1u << i))) continue;
        if (o->crtc_index >= 0 && d->session_active)
            drmModeSetCrtc(o->fd, d->crtcs[o->crtc_index].id, 0, 0, 0, NULL, 0, NULL);
        drm_release_scanout(d, o);
        memset(o, 0, sizeof *o);
    }
}

static void drm_teardown_outputs(WmDrm *d) {
    if (d->egl_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(d->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    drm_retire_outputs(d, 0);
    d->out_count = 0;
    for (int i = 0; i < d->fb_count; i++) {
        if (d->fbs[i].fb != 0) drmModeRmFB(d->fbs[i].fd, d->fbs[i].fb);
    }
    d->fb_count = 0;
}

static int drm_render_surface(WmDrm *d, WmDrmOut *o, uint32_t usage) {
    o->gbm = gbm_surface_create(d->gbm, o->width, o->height, GBM_FORMAT_XRGB8888,
                                GBM_BO_USE_RENDERING | usage);
    if (!o->gbm) return 0;
    o->egl = eglCreateWindowSurface(d->egl_display, d->egl_config, (EGLNativeWindowType)o->gbm, NULL);
    if (o->egl != EGL_NO_SURFACE) return 1;
    gbm_surface_destroy(o->gbm);
    o->gbm = NULL;
    return 0;
}

static int drm_allocate_scanout(WmDrm *d, WmDrmOut *o, drmModeModeInfo *mode) {
    o->width = mode->hdisplay;
    o->height = mode->vdisplay;
    WmDrmConn *conn = &d->conns[o->conn_index];
    o->fd = conn->fd;
    int local = o->fd == d->drm_fd;
    o->route = wmwl_drm_transfer_route(local, 1, conn->importable, conn->displaylink, 0);
    if (o->route == DRM_PRIME && !drm_render_surface(d, o, GBM_BO_USE_LINEAR))
        o->route = wmwl_drm_transfer_route(0, 0, conn->importable, conn->displaylink, 0);
    if (!o->gbm && !drm_render_surface(d, o, local ? GBM_BO_USE_SCANOUT : 0)) return 0;
    if (!conn->legacy && drmModeCreatePropertyBlob(o->fd, mode, sizeof *mode, &o->mode_blob) != 0) {
        drm_release_scanout(d, o);
        return 0;
    }
    return 1;
}

/* Borrow only an unchanged scanout. Mode ordering and resource indices
 * are local to a probe, whereas KMS object IDs survive enumeration. */
static int drm_borrow_scanout(WmDrm *next, int index, const WmDrm *old, uint32_t *keep) {
    WmDrmConn *conn = &next->conns[index];
    if (conn->lessee || conn->non_desktop || conn->crtc_index < 0) return 0;
    const WmDrmCrtc *controller = &next->crtcs[conn->crtc_index];
    for (int i = 0; i < old->out_count; ++i) {
        const WmDrmOut *output = &old->outs[i];
        if (!output->in_use || (*keep & (1u << i))) continue;
        const WmDrmConn *prior = &old->conns[output->conn_index];
        const WmDrmCrtc *source = &old->crtcs[output->crtc_index];
        if (!wmwl_drm_same_head(conn->fd, output->fd, conn->id, prior->id) ||
            prior->legacy != conn->legacy || prior->lessee || prior->non_desktop ||
            source->id != controller->id || (!conn->legacy && !source->plane_id) ||
            source->plane_id != controller->plane_id) continue;
        for (int m = 0; m < conn->mode_count; ++m) {
            if (memcmp(&prior->modes[prior->mode_index], &conn->modes[m], sizeof conn->modes[m])) continue;
            conn->mode_index = m;
            WmDrmOut *copy = &next->outs[next->out_count++];
            *copy = *output;
            copy->conn_index = index;
            copy->crtc_index = conn->crtc_index;
            *keep |= 1u << i;
            return 1;
        }
    }
    return 0;
}

static int drm_prepare_outputs(WmDrm *d, const WmDrm *old, uint32_t *keep) {
    uint32_t borrowed = 0;
    for (int i = 0; i < d->conn_count; i++) {
        WmDrmConn *c = &d->conns[i];
        if (c->lessee || c->non_desktop || c->crtc_index < 0 || c->mode_index < 0) continue;
        if (d->out_count >= WMDRM_MAX_OUTPUTS) break;
        int slot = d->out_count;
        if (old && drm_borrow_scanout(d, i, old, keep)) {
            borrowed |= 1u << slot;
            continue;
        }
        drmModeModeInfo *mode = &c->modes[c->mode_index];
        WmDrmOut *o = &d->outs[d->out_count];
        memset(o, 0, sizeof *o);
        o->in_use = 1;
        o->enabled = 1;
        o->dirty = 1;
        o->conn_index = i;
        o->crtc_index = c->crtc_index;
        o->width = (uint32_t)mode->hdisplay;
        o->height = (uint32_t)mode->vdisplay;
        o->transform = 0;
        o->scale_milli = 1000;
        o->egl = EGL_NO_SURFACE;
        if (!drm_allocate_scanout(d, o, mode)) {
            o->in_use = 0;
            if (!old) continue; /* Allow partial startup. */
            /* Roll back only newly allocated surfaces. Borrowed slots
             * still belong to the live topology until transfer. */
            for (int j = 0; j < slot; ++j)
                if (!(borrowed & (1u << j))) drm_release_scanout(d, &d->outs[j]);
            return 0;
        }
        d->out_count++;
    }
    return 1;
}

/* --- framebuffer cache and atomic commits -------------------------------- */

static uint32_t drm_fb_for_bo(WmDrm *d, WmDrmOut *o, struct gbm_bo *bo) {
    for (int i = 0; i < d->fb_count; i++) {
        if (d->fbs[i].bo == bo) return d->fbs[i].fb;
    }
    if (d->fb_count >= WMDRM_MAX_FBS) return 0;
    uint32_t handle = gbm_bo_get_handle(bo).u32;
    uint32_t stride = gbm_bo_get_stride(bo);
    uint32_t format = gbm_bo_get_format(bo);
    uint32_t w = gbm_bo_get_width(bo);
    uint32_t h = gbm_bo_get_height(bo);
    if (o->route == DRM_PRIME) {
        if (gbm_bo_get_plane_count(bo) != 1 || gbm_bo_get_offset(bo, 0) != 0) return 0;
        uint64_t modifier = gbm_bo_get_modifier(bo);
        if (modifier != DRM_FORMAT_MOD_LINEAR && modifier != DRM_FORMAT_MOD_INVALID) return 0;
        int prime = gbm_bo_get_fd(bo);
        if (prime < 0) return 0;
        int result = drmPrimeFDToHandle(o->fd, prime, &handle);
        close(prime);
        if (result != 0) return 0;
    }
    uint32_t handles[4] = { handle, 0, 0, 0 };
    uint32_t strides[4] = { stride, 0, 0, 0 };
    uint32_t offsets[4] = { 0, 0, 0, 0 };
    uint32_t fb = 0;
    if (drmModeAddFB2(o->fd, w, h, format, handles, strides, offsets, &fb, 0) != 0 &&
        drmModeAddFB(o->fd, w, h, 24, 32, stride, handle, &fb) != 0) fb = 0;
    /* The framebuffer holds its own reference after AddFB. */
    if (o->route == DRM_PRIME) drmCloseBufferHandle(o->fd, handle);
    if (!fb) return 0;
    d->fbs[d->fb_count].fd = o->fd;
    d->fbs[d->fb_count].owner = o->gbm;
    d->fbs[d->fb_count].bo = bo;
    d->fbs[d->fb_count].fb = fb;
    d->fb_count++;
    return fb;
}

/* Disable every cursor/overlay plane the compositor does not use. A plane
 * left enabled by the previous DRM master (GDM's hardware cursor, or a
 * compositor visited across a VT switch) is composited by KMS above the
 * primary plane and never disappears on its own. */
static int drm_add_extra_plane_resets(drmModeAtomicReq *req, const WmDrmCrtc *cr) {
    int ok = 1;
    for (uint32_t i = 0; i < cr->extra_plane_count; ++i) {
        const WmDrmPlaneReset *p = &cr->extra_planes[i];
        ok &= drmModeAtomicAddProperty(req, p->id, p->crtc_prop, 0) >= 0;
        ok &= drmModeAtomicAddProperty(req, p->id, p->fb_prop, 0) >= 0;
    }
    return ok;
}

/* One atomic commit for an output: connector CRTC_ID, CRTC MODE_ID/ACTIVE and
 * the primary plane FB + source/destination rectangles. `modeset` is a
 * blocking commit that may change the mode; otherwise it is a non-blocking
 * page flip. */
static int drm_commit_output(WmDrm *d, WmDrmOut *o, uint32_t fb, int modeset) {
    WmDrmConn *c = &d->conns[o->conn_index];
    WmDrmCrtc *cr = &d->crtcs[o->crtc_index];
    if (c->legacy) {
        if (modeset) (void)drmModeSetCursor(o->fd, cr->id, 0, 0, 0);
        return drmModeSetCrtc(o->fd, cr->id, fb, 0, 0, &c->id, 1, &c->modes[c->mode_index]) == 0;
    }
    if (c->crtc_prop == 0 || cr->mode_prop == 0 || cr->active_prop == 0
        || cr->plane_id == 0 || cr->p_fb == 0) return 0;
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    if (req == NULL) return 0;
    int ok = 1;
    ok &= drmModeAtomicAddProperty(req, c->id, c->crtc_prop, cr->id) >= 0;
    ok &= drmModeAtomicAddProperty(req, cr->id, cr->mode_prop, o->mode_blob) >= 0;
    ok &= drmModeAtomicAddProperty(req, cr->id, cr->active_prop, 1) >= 0;
    ok &= drmModeAtomicAddProperty(req, cr->plane_id, cr->p_fb, fb) >= 0;
    ok &= drmModeAtomicAddProperty(req, cr->plane_id, cr->p_crtc, cr->id) >= 0;
    ok &= drmModeAtomicAddProperty(req, cr->plane_id, cr->p_src_x, 0) >= 0;
    ok &= drmModeAtomicAddProperty(req, cr->plane_id, cr->p_src_y, 0) >= 0;
    ok &= drmModeAtomicAddProperty(req, cr->plane_id, cr->p_src_w, (uint64_t)o->width << 16) >= 0;
    ok &= drmModeAtomicAddProperty(req, cr->plane_id, cr->p_src_h, (uint64_t)o->height << 16) >= 0;
    ok &= drmModeAtomicAddProperty(req, cr->plane_id, cr->p_crtc_x, 0) >= 0;
    ok &= drmModeAtomicAddProperty(req, cr->plane_id, cr->p_crtc_y, 0) >= 0;
    ok &= drmModeAtomicAddProperty(req, cr->plane_id, cr->p_crtc_w, o->width) >= 0;
    ok &= drmModeAtomicAddProperty(req, cr->plane_id, cr->p_crtc_h, o->height) >= 0;
    if (modeset) ok &= drm_add_extra_plane_resets(req, cr);
    uint32_t flags = modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET
                             : (DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT);
    /* Slots move across hotplug. Never give KMS an output address that
     * could belong to another scanout when the event is dispatched. */
    static uintptr_t sequence;
    if (!modeset && ++sequence == 0) ++sequence;
    uintptr_t cookie = modeset ? 0 : sequence;
    int ret = ok ? drmModeAtomicCommit(o->fd, req, flags, (void *)cookie) : -1;
    if (ret == 0) o->flip_cookie = cookie;
    drmModeAtomicFree(req);
    return ret == 0;
}

static WmDrmOut *drm_find_flip(WmDrm *d, uintptr_t cookie) {
    if (!cookie) return NULL;
    for (int i = 0; i < d->out_count; ++i)
        if (d->outs[i].flip_cookie == cookie) return &d->outs[i];
    return NULL;
}

static void drm_page_flip_handler(int fd, unsigned int frame, unsigned int sec,
                                 unsigned int usec, void *data) {
    (void)frame; (void)sec; (void)usec;
    WmDrmOut *o = drm_find_flip(&g_drm, (uintptr_t)data);
    if (!o || o->fd != fd) return;
    drm_retire_flip(o);
    if (o->dirty) mark_dirty(&g_host);
}

static int drm_fd_dispatch(int fd, uint32_t mask, void *data) {
    (void)mask;
    (void)data;
    drmEventContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.version = 2;
    ctx.page_flip_handler = drm_page_flip_handler;
    drmHandleEvent(fd, &ctx);
    return 0;
}

/* Re-commit every output after VT resume (master was lost, CRTC state may be
 * stale). No GL needed: the last scanned-out buffer is re-submitted. */
static void drm_restore_outputs(WmDrm *d) {
    for (int i = 0; i < d->out_count; i++) {
        WmDrmOut *o = &d->outs[i];
        if (!o->enabled) continue;
        drm_retire_flip(o);
        uint32_t fb = o->copies[o->current_copy].fb;
        if (o->front) fb = drm_fb_for_bo(d, o, o->front);
        else if (!fb) { o->dirty = 1; continue; }
        if (fb == 0 || !drm_commit_output(d, o, fb, 1)) {
            o->needs_modeset = 1;
            fprintf(stderr, "instantwm: failed to restore output %d after VT switch\n", i);
        }
        o->dirty = 1;
    }
    mark_dirty(&g_host);
}

/* --- render -------------------------------------------------------------- */

static void drm_draw_head(WmwlHost *h, WmDrmOut *o) {
    render_output_scene(h, o->width, o->height, o->x, o->y,
                        o->transform, o->scale_milli / 1000.0, o->mirror, CURSOR_PASS_ALL);
}

static int drm_submit_copy(WmDrm *d, WmDrmOut *o) {
    if (!o->width || !o->height || (uint64_t)o->width * o->height > WM_MAX_BUFFER_PIXELS) return 0;
    int index = 1 - o->current_copy;
    WmDrmCopy *copy = &o->copies[index];
    if (!copy->pixels && !drm_copy_allocate(o, copy)) return 0;
    if (!o->readback) o->readback = malloc((size_t)o->width * o->height * 4);
    if (!o->readback) return 0;
    glReadPixels(0, 0, o->width, o->height, GL_RGBA, GL_UNSIGNED_BYTE, o->readback);
    if (glGetError() != GL_NO_ERROR) return 0;
    drm_copy_pixels(copy, o->readback, o->width, o->height);
    if (!drm_commit_output(d, o, copy->fb, 1)) return 0;
    o->current_copy = index;
    if (o->front) gbm_surface_release_buffer(o->gbm, o->front);
    o->front = NULL;
    o->needs_modeset = 0;
    return 1;
}

static int drm_submit_head(WmDrm *d, WmwlHost *h, WmDrmOut *o) {
    drm_draw_head(h, o);
    if (o->route == DRM_COPY) return drm_submit_copy(d, o);
    struct gbm_bo *bo = NULL;
    if (eglSwapBuffers(d->egl_display, o->egl)) bo = gbm_surface_lock_front_buffer(o->gbm);
    uint32_t fb = bo ? drm_fb_for_bo(d, o, bo) : 0;
    int blocking = o->route != DRM_LOCAL || !o->front || o->needs_modeset;
    if (fb && drm_commit_output(d, o, fb, blocking)) {
        if (blocking) {
            if (o->front) gbm_surface_release_buffer(o->gbm, o->front);
            o->needs_modeset = 0;
            o->front = bo;
        } else {
            o->pending = bo;
        }
        return 1;
    }
    if (bo) gbm_surface_release_buffer(o->gbm, bo);
    if (o->route != DRM_PRIME) return 0;
    fprintf(stderr, "instantwm: %s PRIME submission failed, retrying via CPU copy\n",
            d->conns[o->conn_index].name);
    o->route = wmwl_drm_transfer_route(0, 1, 1, 0, 1);
    /* Swap invalidated the back buffer. Redraw before reading pixels. */
    drm_draw_head(h, o);
    return drm_submit_copy(d, o);
}

static int drm_render(WmwlHost *h) {
    WmDrm *d = &g_drm;
    if (!h->gl_ready) return 0;
    int rendered = 0;
    for (int i = 0; i < d->out_count; i++) {
        WmDrmOut *o = &d->outs[i];
        if (!o->enabled || o->egl == EGL_NO_SURFACE) continue;
        if (!h->dirty && !o->dirty) continue;
        if (o->flip_cookie) { o->dirty = 1; continue; }
        if (!eglMakeCurrent(d->egl_display, o->egl, o->egl, d->egl_context)) continue;
        h->egl_surface = o->egl;
        if (drm_submit_head(d, h, o)) {
            o->dirty = 0;
            rendered = 1;
        } else {
            o->dirty = 1;
        }
    }
    return rendered;
}

/* --- tablet tool/pad translation (libinput -> wayland_tablet) ------------ */

static uint32_t drm_tablet_tool_type_code(uint32_t li_type) {
    switch (li_type) {
    case LIBINPUT_TABLET_TOOL_TYPE_PEN: return 0x140u;      /* pen */
    case LIBINPUT_TABLET_TOOL_TYPE_ERASER: return 0x141u;   /* eraser */
    case LIBINPUT_TABLET_TOOL_TYPE_BRUSH: return 0x142u;    /* brush */
    case LIBINPUT_TABLET_TOOL_TYPE_PENCIL: return 0x143u;   /* pencil */
    case LIBINPUT_TABLET_TOOL_TYPE_AIRBRUSH: return 0x144u; /* airbrush */
    case LIBINPUT_TABLET_TOOL_TYPE_MOUSE: return 0x146u;    /* mouse */
    case LIBINPUT_TABLET_TOOL_TYPE_LENS: return 0x147u;     /* lens */
    default: return 0x140u;                                 /* totem/unknown -> pen */
    }
}

static uint32_t drm_tablet_caps_mask_flags(uint32_t has_tilt, uint32_t has_pressure,
                                           uint32_t has_distance, uint32_t has_rotation,
                                           uint32_t has_slider, uint32_t has_wheel) {
    uint32_t mask = 0u;
    if (has_tilt) mask |= 1u << 1u;       /* ZWP_TABLET_TOOL_V2_CAPABILITY_TILT */
    if (has_pressure) mask |= 1u << 2u;   /* PRESSURE */
    if (has_distance) mask |= 1u << 3u;   /* DISTANCE */
    if (has_rotation) mask |= 1u << 4u;   /* ROTATION */
    if (has_slider) mask |= 1u << 5u;     /* SLIDER */
    if (has_wheel) mask |= 1u << 6u;      /* WHEEL */
    return mask;
}

static double drm_clamp01(double v) {
    if (!(v == v)) return 0.0;
    if (v < 0.0) return 0.0;
    if (v > 1.0) return 1.0;
    return v;
}

static uint32_t drm_tablet_unit_u32(double v) {
    v = drm_clamp01(v);
    return (uint32_t)(v * 65535.0 + 0.5);
}

static int32_t drm_tablet_slider_i32(double v) {
    return (int32_t)drm_tablet_unit_u32(v);
}

static wl_fixed_t drm_tablet_deg_fixed(double deg) {
    if (!(deg == deg)) deg = 0.0;
    if (deg < -360.0) deg = -360.0;
    if (deg > 360.0) deg = 360.0;
    return wl_fixed_from_double(deg);
}

static uint32_t drm_tablet_pad_source_code(int source) {
    (void)source; /* protocol only defines FINGER (1) */
    return 1u;
}

static wl_fixed_t drm_tablet_ring_angle_fixed(double pos) {
    return wl_fixed_from_double(drm_clamp01(pos) * 360.0);
}

static uint32_t drm_tablet_strip_position_code(double pos) {
    return drm_tablet_unit_u32(pos);
}

/* Map a normalized axis to the global output layout (Rust DRM tablet axis
 * maps across the layout bounds). The coordinate is confined to the last
 * logical pixel so hit testing never lands past the output edge. */
static void drm_tablet_axis_point(int32_t layout_x, int32_t layout_y,
                                  int32_t layout_w, int32_t layout_h,
                                  double nx, double ny, double *out_x, double *out_y) {
    nx = drm_clamp01(nx);
    ny = drm_clamp01(ny);
    int32_t w = layout_w > 1 ? layout_w - 1 : 1;
    int32_t h = layout_h > 1 ? layout_h - 1 : 1;
    *out_x = (double)layout_x + nx * (double)w;
    *out_y = (double)layout_y + ny * (double)h;
}

static WmDrmTabletDev *drm_tablet_dev_slot(WmDrm *d, struct libinput_device *dev, int create) {
    for (int i = 0; i < d->tablet_dev_count; i++) {
        if (d->tablet_devs[i].dev == dev) return &d->tablet_devs[i];
    }
    if (!create) return NULL;
    WmDrmTabletDev *slot = NULL;
    for (int i = 0; i < d->tablet_dev_count; i++) {
        if (d->tablet_devs[i].dev == NULL) { slot = &d->tablet_devs[i]; break; }
    }
    if (slot == NULL) {
        if (d->tablet_dev_count >= WMDRM_MAX_DEVICES) return NULL;
        slot = &d->tablet_devs[d->tablet_dev_count++];
    }
    memset(slot, 0, sizeof *slot);
    slot->dev = dev;
    slot->tablet_idx = -1;
    slot->pad_idx = -1;
    return slot;
}

static uint32_t drm_tablet_bus_type(struct libinput_device *dev) {
    struct udev_device *ud = libinput_device_get_udev_device(dev);
    if (ud == NULL) return 0u;
    const char *bus = udev_device_get_property_value(ud, "ID_BUS");
    uint32_t out = 0u;
    if (bus != NULL) {
        if (strcmp(bus, "usb") == 0) out = 3u;
        else if (strcmp(bus, "bluetooth") == 0) out = 5u;
        else if (strcmp(bus, "i2c") == 0) out = 24u;
        else if (strcmp(bus, "virtual") == 0) out = 6u;
        else if (strcmp(bus, "serial") == 0) out = 17u;
    }
    udev_device_unref(ud);
    return out;
}

static void drm_tablet_register_device(WmDrm *d, struct libinput_device *dev) {
    int tool_cap = libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_TABLET_TOOL);
    int pad_cap = libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_TABLET_PAD);
    if (!tool_cap && !pad_cap) return;
    WmDrmTabletDev *slot = drm_tablet_dev_slot(d, dev, 1);
    if (slot == NULL) return;
    const char *sysname = libinput_device_get_sysname(dev);
    const char *name = libinput_device_get_name(dev);
    if (slot->tablet_idx < 0 && tool_cap) {
        slot->tablet_idx = host_tablet_add(&g_host, name,
            libinput_device_get_id_vendor(dev), libinput_device_get_id_product(dev),
            sysname != NULL ? sysname : "", drm_tablet_bus_type(dev));
    }
    if (slot->pad_idx < 0 && pad_cap) {
        uint32_t buttons = libinput_device_tablet_pad_get_num_buttons(dev);
        uint32_t rings = libinput_device_tablet_pad_get_num_rings(dev);
        uint32_t strips = libinput_device_tablet_pad_get_num_strips(dev);
        /* libinput in this tree has no dial getter; dial stays host-injected. */
        slot->pad_idx = host_tablet_pad_add(&g_host, sysname != NULL ? sysname : "",
                                            buttons, rings > 0u ? 1 : 0,
                                            strips > 0u ? 1 : 0, 0);
        slot->pad_mode = 0u;
        slot->pad_mode_valid = 0;
    }
}

static void drm_tablet_unregister_device(WmDrm *d, struct libinput_device *dev) {
    WmDrmTabletDev *slot = drm_tablet_dev_slot(d, dev, 0);
    if (slot == NULL) return;
    if (slot->tablet_idx >= 0) {
        for (int i = 0; i < d->tablet_tool_count; i++) {
            WmDrmToolEntry *e = &d->tablet_tools[i];
            if (e->tablet_idx != slot->tablet_idx) continue;
            if (e->host_idx >= 0) host_tablet_tool_remove(&g_host, e->host_idx);
            e->tool = NULL;
            e->host_idx = -1;
            e->tablet_idx = -1;
        }
        host_tablet_remove(&g_host, slot->tablet_idx);
    }
    if (slot->pad_idx >= 0) host_tablet_pad_remove(&g_host, slot->pad_idx);
    slot->dev = NULL;
    slot->tablet_idx = -1;
    slot->pad_idx = -1;
}

static int drm_tablet_tool_ensure(WmDrm *d, struct libinput_device *dev,
                                  struct libinput_tablet_tool *tool) {
    if (dev == NULL || tool == NULL) return -1;
    for (int i = 0; i < d->tablet_tool_count; i++) {
        if (d->tablet_tools[i].tool == tool && d->tablet_tools[i].host_idx >= 0)
            return d->tablet_tools[i].host_idx;
    }
    WmDrmTabletDev *slot = drm_tablet_dev_slot(d, dev, 1);
    if (slot == NULL) return -1;
    if (slot->tablet_idx < 0) {
        drm_tablet_register_device(d, dev);
        slot = drm_tablet_dev_slot(d, dev, 1);
        if (slot == NULL || slot->tablet_idx < 0) return -1;
    }
    uint32_t li_type = (uint32_t)libinput_tablet_tool_get_type(tool);
    uint64_t serial = libinput_tablet_tool_get_serial(tool);
    uint64_t tool_id = libinput_tablet_tool_get_tool_id(tool);
    uint32_t caps = drm_tablet_caps_mask_flags(
        libinput_tablet_tool_has_tilt(tool) != 0,
        libinput_tablet_tool_has_pressure(tool) != 0,
        libinput_tablet_tool_has_distance(tool) != 0,
        libinput_tablet_tool_has_rotation(tool) != 0,
        libinput_tablet_tool_has_slider(tool) != 0,
        libinput_tablet_tool_has_wheel(tool) != 0);
    for (int i = 0; i < d->tablet_tool_count; i++) {
        WmDrmToolEntry *e = &d->tablet_tools[i];
        if (e->host_idx < 0 || e->tablet_idx != slot->tablet_idx) continue;
        if (e->li_type == li_type && e->serial == serial && e->tool_id == tool_id) {
            e->tool = tool;
            return e->host_idx;
        }
    }
    int host_idx = host_tablet_tool_add(&g_host, drm_tablet_tool_type_code(li_type),
                                        serial, tool_id, caps);
    if (host_idx < 0) return -1;
    if (d->tablet_tool_count < WMDRM_MAX_TABLET_TOOLS) {
        WmDrmToolEntry *e = &d->tablet_tools[d->tablet_tool_count++];
        e->tool = tool;
        e->host_idx = host_idx;
        e->tablet_idx = slot->tablet_idx;
        e->li_type = li_type;
        e->serial = serial;
        e->tool_id = tool_id;
    }
    return host_idx;
}

static void drm_tablet_tool_forget_pointer(int host_idx) {
    for (int i = 0; i < g_drm.tablet_tool_count; i++) {
        if (g_drm.tablet_tools[i].host_idx == host_idx) g_drm.tablet_tools[i].tool = NULL;
    }
}

static void drm_tablet_send_axes(WmwlHost *h, int tool_idx, uint32_t time,
                                 uint32_t mask, uint32_t pressure, uint32_t distance,
                                 wl_fixed_t tilt_x, wl_fixed_t tilt_y,
                                 wl_fixed_t rotation, int32_t slider,
                                 wl_fixed_t wheel_deg, int32_t wheel_clicks) {
    if (mask & 1u) host_tablet_tool_pressure(h, tool_idx, pressure);
    if (mask & 2u) host_tablet_tool_distance(h, tool_idx, distance);
    if (mask & 4u) host_tablet_tool_tilt(h, tool_idx, tilt_x, tilt_y);
    if (mask & 8u) host_tablet_tool_rotation(h, tool_idx, rotation);
    if (mask & 16u) host_tablet_tool_slider(h, tool_idx, slider);
    if (mask & 32u) host_tablet_tool_wheel(h, tool_idx, wheel_deg, wheel_clicks);
    host_tablet_tool_frame(h, tool_idx, time);
}

static void drm_tablet_tip_event(WmwlHost *h, int tool_idx, int down, uint32_t time) {
    if (down) host_tablet_tool_down(h, tool_idx, time);
    else host_tablet_tool_up(h, tool_idx, time);
    host_tablet_tool_frame(h, tool_idx, time);
}

static void drm_tablet_button_event(WmwlHost *h, int tool_idx, uint32_t button,
                                    int pressed, uint32_t time) {
    host_tablet_tool_button(h, tool_idx, button, pressed);
    host_tablet_tool_frame(h, tool_idx, time);
}

static void drm_tablet_pad_ring_event(WmwlHost *h, int pad_idx, int source,
                                      double pos, uint32_t time) {
    if (pos < 0.0) {
        host_tablet_pad_ring_stop(h, pad_idx);
    } else {
        host_tablet_pad_ring_source(h, pad_idx, drm_tablet_pad_source_code(source));
        host_tablet_pad_ring_angle(h, pad_idx, drm_tablet_ring_angle_fixed(pos));
    }
    host_tablet_pad_ring_frame(h, pad_idx, time);
}

static void drm_tablet_pad_strip_event(WmwlHost *h, int pad_idx, int source,
                                       double pos, uint32_t time) {
    if (pos < 0.0) {
        host_tablet_pad_strip_stop(h, pad_idx);
    } else {
        host_tablet_pad_strip_source(h, pad_idx, drm_tablet_pad_source_code(source));
        host_tablet_pad_strip_position(h, pad_idx, drm_tablet_strip_position_code(pos));
    }
    host_tablet_pad_strip_frame(h, pad_idx, time);
}

static void drm_tablet_pad_sync_mode(WmDrm *d, WmDrmTabletDev *slot,
                                     struct libinput_event_tablet_pad *pe,
                                     uint32_t time) {
    if (slot == NULL || slot->pad_idx < 0) return;
    struct libinput_tablet_pad_mode_group *grp = libinput_event_tablet_pad_get_mode_group(pe);
    uint32_t mode = grp != NULL ? libinput_tablet_pad_mode_group_get_mode(grp)
                                : libinput_event_tablet_pad_get_mode(pe);
    if (!slot->pad_mode_valid || slot->pad_mode != mode) {
        slot->pad_mode = mode;
        slot->pad_mode_valid = 1;
        host_tablet_pad_mode(&g_host, slot->pad_idx, time, mode);
    }
}

/* --- libinput dispatch --------------------------------------------------- */

static double drm_clamp_axis(double value, int origin, int extent) {
    double last = (double)origin + (extent > 0 ? extent - 1 : 0);
    return value < origin ? origin : value > last ? last : value;
}

static void drm_pointer_move(WmDrm *d, double x, double y) {
    WmwlHost *h = &g_host;
    x = drm_clamp_axis(x, d->min_x, d->width);
    y = drm_clamp_axis(y, d->min_y, d->height);
    host_pointer_motion(h, x, y);
}

/* Use the same axis batching for clients and WM wheel bindings as nested
 * Wayland. A zero finger delta ends just that axis. */
void drm_scroll_axis(WmwlHost *h, uint32_t source, uint32_t axis, uint32_t time,
                     double amount, double steps120) {
    host_axis_set_source(h, source);
    if (source == WL_POINTER_AXIS_SOURCE_FINGER && amount == 0.0) {
        host_axis_set_stop(h, axis, time);
        return;
    }
    host_axis_add(h, axis, wl_fixed_from_double(amount));
    if (source == WL_POINTER_AXIS_SOURCE_WHEEL)
        host_axis_set_value120(h, axis, (int32_t)round(steps120));
}

static void drm_scroll(WmwlHost *h, struct libinput_event_pointer *event,
                       enum libinput_event_type type) {
    uint32_t source = type == LIBINPUT_EVENT_POINTER_SCROLL_WHEEL ? WL_POINTER_AXIS_SOURCE_WHEEL :
                      type == LIBINPUT_EVENT_POINTER_SCROLL_FINGER ? WL_POINTER_AXIS_SOURCE_FINGER :
                      WL_POINTER_AXIS_SOURCE_CONTINUOUS;
    for (int i = 0; i < 2; ++i) {
        enum libinput_pointer_axis axis = i ? LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL :
                                              LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL;
        if (!libinput_event_pointer_has_axis(event, axis)) continue;
        double steps = source == WL_POINTER_AXIS_SOURCE_WHEEL ?
            libinput_event_pointer_get_scroll_value_v120(event, axis) : 0.0;
        drm_scroll_axis(h, source, i ? WL_POINTER_AXIS_HORIZONTAL_SCROLL : WL_POINTER_AXIS_VERTICAL_SCROLL,
                        libinput_event_pointer_get_time(event),
                        libinput_event_pointer_get_scroll_value(event, axis), steps);
    }
    host_axis_frame(h);
}

static void drm_send_modifiers(WmwlHost *h) {
    if (h->xkb_state == NULL) return;
    h->mods_depressed = xkb_state_serialize_mods(h->xkb_state, XKB_STATE_MODS_DEPRESSED);
    h->mods_latched = xkb_state_serialize_mods(h->xkb_state, XKB_STATE_MODS_LATCHED);
    h->mods_locked = xkb_state_serialize_mods(h->xkb_state, XKB_STATE_MODS_LOCKED);
    h->mods_group = xkb_state_serialize_layout(h->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
    modifiers_send(h);
}

extern uint32_t wmwl_switch_vt(uint32_t code, uint32_t mods);

static void drm_queue_pad_binding(WmDrm *d, WmwlHost *h, struct libinput_device *dev,
                                  uint32_t button, int pressed) {
    if (!pressed || !d->session_active || (h->session_lock && h->session_lock->active)) return;
    for (int i = 0; i < d->input_dev_count; i++) {
        if (d->input_devs[i] != dev) continue;
        WmwlEvent press = event_new(WM_EVENT_TABLET_PAD_PRESS, 0);
        press.button = button;
        press.mode = (uint32_t)i;
        press.serial = d->input_generation;
        push_event(h, press);
        return;
    }
}

/* Only keys passed to XKB own a release. This also suppresses the
 * function-key release after a VT request and late releases on resume. */
static uint32_t drm_keyboard_event(WmDrm *d, WmwlHost *h, uint32_t code, int pressed) {
    if (!d->session_active || code >= WM_KEY_STATE_CAP || d->held_keys[code] == pressed) return 0;
    uint32_t vt = pressed && h->xkb_state ? wmwl_switch_vt(code, x11_mods_of(h->xkb_state)) : 0;
    if (vt) {
        shortcut_cancel(h);
        return vt;
    }
    d->held_keys[code] = pressed;
    host_key(h, code, pressed);
    drm_send_modifiers(h);
    mark_dirty(h);
    return 0;
}

static void drm_handle_input(WmDrm *d, struct libinput_event *ev) {
    WmwlHost *h = &g_host;
    enum libinput_event_type type = libinput_event_get_type(ev);
    struct libinput_device *dev = libinput_event_get_device(ev);
    switch (type) {
    case LIBINPUT_EVENT_DEVICE_ADDED:
        if (d->input_dev_count < WMDRM_MAX_DEVICES) d->input_devs[d->input_dev_count++] = dev;
        if (libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_TOUCH)) {
            h->touch_available = 1;
            seat_capabilities_update(h);
        }
        drm_tablet_register_device(d, dev);
        drm_lid_device_added(d, dev);
        d->devices_changed = 1;
        return;
    case LIBINPUT_EVENT_DEVICE_REMOVED:
        if (libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_KEYBOARD))
            shortcut_cancel(h);
        for (int i = 0; i < d->input_dev_count; i++) {
            if (d->input_devs[i] == dev) {
                d->input_devs[i] = d->input_devs[d->input_dev_count - 1];
                d->input_dev_count--;
                d->input_generation++;
                break;
            }
        }
        drm_tablet_unregister_device(d, dev);
        drm_lid_device_removed(d, dev);
        return;
    case LIBINPUT_EVENT_SWITCH_TOGGLE: {
        struct libinput_event_switch *se = libinput_event_get_switch_event(ev);
        if (libinput_event_switch_get_switch(se) == LIBINPUT_SWITCH_LID) {
            int closed = libinput_event_switch_get_switch_state(se) == LIBINPUT_SWITCH_STATE_ON;
            drm_lid_switch(d, dev, closed);
        }
        return;
    }
    case LIBINPUT_EVENT_KEYBOARD_KEY: {
        struct libinput_event_keyboard *ke = libinput_event_get_keyboard_event(ev);
        uint32_t code = libinput_event_keyboard_get_key(ke);
        int pressed = libinput_event_keyboard_get_key_state(ke) == LIBINPUT_KEY_STATE_PRESSED;
        /* Count the first press and last release across all seat keyboards. */
        if (libinput_event_keyboard_get_seat_key_count(ke) != (uint32_t)pressed) return;
        uint32_t vt = drm_keyboard_event(d, h, code, pressed);
        if (vt && libseat_switch_session(d->seat, (int)vt) < 0)
            perror("instantwm: switch VT");
        return;
    }
    case LIBINPUT_EVENT_POINTER_MOTION: {
        struct libinput_event_pointer *pe = libinput_event_get_pointer_event(ev);
        drm_pointer_move(d, h->pointer_x + libinput_event_pointer_get_dx(pe),
                         h->pointer_y + libinput_event_pointer_get_dy(pe));
        mark_dirty(h);
        return;
    }
    case LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE: {
        struct libinput_event_pointer *pe = libinput_event_get_pointer_event(ev);
        double x = libinput_event_pointer_get_absolute_x_transformed(pe, d->width > 0 ? (uint32_t)d->width : 1u);
        double y = libinput_event_pointer_get_absolute_y_transformed(pe, d->height > 0 ? (uint32_t)d->height : 1u);
        drm_pointer_move(d, x + d->min_x, y + d->min_y);
        mark_dirty(h);
        return;
    }
    case LIBINPUT_EVENT_POINTER_BUTTON: {
        struct libinput_event_pointer *pe = libinput_event_get_pointer_event(ev);
        uint32_t button = libinput_event_pointer_get_button(pe);
        int pressed = libinput_event_pointer_get_button_state(pe) == LIBINPUT_BUTTON_STATE_PRESSED;
        host_pointer_button(h, button, pressed);
        mark_dirty(h);
        return;
    }
    case LIBINPUT_EVENT_POINTER_AXIS:
        return; /* compatibility duplicate of the source-specific events */
    case LIBINPUT_EVENT_POINTER_SCROLL_WHEEL:
    case LIBINPUT_EVENT_POINTER_SCROLL_FINGER:
    case LIBINPUT_EVENT_POINTER_SCROLL_CONTINUOUS:
        drm_scroll(h, libinput_event_get_pointer_event(ev), type);
        return;
    case LIBINPUT_EVENT_GESTURE_SWIPE_BEGIN:
    case LIBINPUT_EVENT_GESTURE_SWIPE_UPDATE:
    case LIBINPUT_EVENT_GESTURE_SWIPE_END:
    case LIBINPUT_EVENT_GESTURE_PINCH_BEGIN:
    case LIBINPUT_EVENT_GESTURE_PINCH_UPDATE:
    case LIBINPUT_EVENT_GESTURE_PINCH_END:
    case LIBINPUT_EVENT_GESTURE_HOLD_BEGIN:
    case LIBINPUT_EVENT_GESTURE_HOLD_END: {
        struct libinput_event_gesture *gesture = libinput_event_get_gesture_event(ev);
        uint32_t time = libinput_event_gesture_get_time(gesture);
        uint32_t fingers = libinput_event_gesture_get_finger_count(gesture);
        idle_activity(h);
        switch (type) {
        case LIBINPUT_EVENT_GESTURE_SWIPE_BEGIN: host_gesture_swipe_begin(h, time, fingers); break;
        case LIBINPUT_EVENT_GESTURE_PINCH_BEGIN: host_gesture_pinch_begin(h, time, fingers); break;
        case LIBINPUT_EVENT_GESTURE_HOLD_BEGIN: host_gesture_hold_begin(h, time, fingers); break;
        case LIBINPUT_EVENT_GESTURE_PINCH_UPDATE:
        case LIBINPUT_EVENT_GESTURE_SWIPE_UPDATE: {
            wl_fixed_t dx = wl_fixed_from_double(libinput_event_gesture_get_dx(gesture));
            wl_fixed_t dy = wl_fixed_from_double(libinput_event_gesture_get_dy(gesture));
            if (type == LIBINPUT_EVENT_GESTURE_SWIPE_UPDATE) host_gesture_swipe_update(h, time, dx, dy);
            else host_gesture_pinch_update(h, time, dx, dy,
                wl_fixed_from_double(libinput_event_gesture_get_scale(gesture)),
                wl_fixed_from_double(libinput_event_gesture_get_angle_delta(gesture)));
            break;
        }
        default: {
            int cancelled = libinput_event_gesture_get_cancelled(gesture);
            if (type == LIBINPUT_EVENT_GESTURE_SWIPE_END) host_gesture_swipe_end(h, time, cancelled);
            else if (type == LIBINPUT_EVENT_GESTURE_PINCH_END) host_gesture_pinch_end(h, time, cancelled);
            else host_gesture_hold_end(h, time, cancelled);
        }
        }
        return;
    }
    case LIBINPUT_EVENT_TOUCH_DOWN:
    case LIBINPUT_EVENT_TOUCH_MOTION: {
        struct libinput_event_touch *te = libinput_event_get_touch_event(ev);
        /* Rust normalized_touch_position: x_transformed(1)/y_transformed(1)
         * give normalized [0,1] coordinates; map through the device target. */
        double nx = libinput_event_touch_get_x_transformed(te, 1u);
        double ny = libinput_event_touch_get_y_transformed(te, 1u);
        WmDrmTouchDevice tdev = drm_touch_device_of(dev);
        int32_t slot = libinput_event_touch_get_slot(te);
        if (slot < 0) slot = 0;
        uint32_t time = libinput_event_touch_get_time(te);
        drm_touch_deliver(d, &tdev, type == LIBINPUT_EVENT_TOUCH_DOWN, slot, time, nx, ny);
        mark_dirty(h);
        return;
    }
    case LIBINPUT_EVENT_TOUCH_UP: {
        struct libinput_event_touch *te = libinput_event_get_touch_event(ev);
        int32_t slot = libinput_event_touch_get_slot(te);
        if (slot < 0) slot = 0;
        host_touch_up(h, slot, libinput_event_touch_get_time(te));
        mark_dirty(h);
        return;
    }
    case LIBINPUT_EVENT_TOUCH_CANCEL:
        host_touch_cancel(h);
        mark_dirty(h);
        return;
    case LIBINPUT_EVENT_TOUCH_FRAME:
        host_touch_frame(h);
        mark_dirty(h);
        return;
    case LIBINPUT_EVENT_TABLET_TOOL_AXIS: {
        struct libinput_event_tablet_tool *te = libinput_event_get_tablet_tool_event(ev);
        struct libinput_tablet_tool *tool = libinput_event_tablet_tool_get_tool(te);
        int tool_idx = drm_tablet_tool_ensure(d, dev, tool);
        if (tool_idx < 0) return;
        double x = libinput_event_tablet_tool_get_x_transformed(te, d->width > 0 ? (uint32_t)d->width : 1u);
        double y = libinput_event_tablet_tool_get_y_transformed(te, d->height > 0 ? (uint32_t)d->height : 1u);
        x = drm_clamp_axis(x + d->min_x, d->min_x, d->width);
        y = drm_clamp_axis(y + d->min_y, d->min_y, d->height);
        h->pointer_x = x;
        h->pointer_y = y;
        uint32_t time = libinput_event_tablet_tool_get_time(te);
        host_tablet_tool_motion(h, tool_idx, time, x, y);
        uint32_t mask = 0u;
        if (libinput_event_tablet_tool_pressure_has_changed(te)) mask |= 1u;
        if (libinput_event_tablet_tool_distance_has_changed(te)) mask |= 2u;
        if (libinput_event_tablet_tool_tilt_x_has_changed(te)
            || libinput_event_tablet_tool_tilt_y_has_changed(te)) mask |= 4u;
        if (libinput_event_tablet_tool_rotation_has_changed(te)) mask |= 8u;
        if (libinput_event_tablet_tool_slider_has_changed(te)) mask |= 16u;
        if (libinput_event_tablet_tool_wheel_has_changed(te)) mask |= 32u;
        drm_tablet_send_axes(h, tool_idx, time, mask,
            drm_tablet_unit_u32(libinput_event_tablet_tool_get_pressure(te)),
            drm_tablet_unit_u32(libinput_event_tablet_tool_get_distance(te)),
            drm_tablet_deg_fixed(libinput_event_tablet_tool_get_tilt_x(te)),
            drm_tablet_deg_fixed(libinput_event_tablet_tool_get_tilt_y(te)),
            drm_tablet_deg_fixed(libinput_event_tablet_tool_get_rotation(te)),
            drm_tablet_slider_i32(libinput_event_tablet_tool_get_slider_position(te)),
            drm_tablet_deg_fixed(libinput_event_tablet_tool_get_wheel_delta(te)),
            libinput_event_tablet_tool_get_wheel_delta_discrete(te));
        mark_dirty(h);
        return;
    }
    case LIBINPUT_EVENT_TABLET_TOOL_PROXIMITY: {
        struct libinput_event_tablet_tool *te = libinput_event_get_tablet_tool_event(ev);
        struct libinput_tablet_tool *tool = libinput_event_tablet_tool_get_tool(te);
        int tool_idx = drm_tablet_tool_ensure(d, dev, tool);
        if (tool_idx < 0) return;
        int inside = libinput_event_tablet_tool_get_proximity_state(te)
            == LIBINPUT_TABLET_TOOL_PROXIMITY_STATE_IN;
        uint32_t time = libinput_event_tablet_tool_get_time(te);
        WmDrmTabletDev *slot = drm_tablet_dev_slot(d, dev, 1);
        int tablet_idx = slot != NULL && slot->tablet_idx >= 0 ? slot->tablet_idx : 0;
        if (!inside) {
            host_tablet_tool_proximity_out(h, tool_idx, time);
            host_tablet_tool_frame(h, tool_idx, time);
            drm_tablet_tool_forget_pointer(tool_idx);
            mark_dirty(h);
            return;
        }
        double x = libinput_event_tablet_tool_get_x_transformed(te, d->width > 0 ? (uint32_t)d->width : 1u);
        double y = libinput_event_tablet_tool_get_y_transformed(te, d->height > 0 ? (uint32_t)d->height : 1u);
        x = drm_clamp_axis(x + d->min_x, d->min_x, d->width);
        y = drm_clamp_axis(y + d->min_y, d->min_y, d->height);
        h->pointer_x = x;
        h->pointer_y = y;
        host_tablet_tool_proximity_in(h, tool_idx, tablet_idx, x, y, time);
        uint32_t mask = 0u;
        if (libinput_event_tablet_tool_pressure_has_changed(te)) mask |= 1u;
        if (libinput_event_tablet_tool_distance_has_changed(te)) mask |= 2u;
        if (libinput_event_tablet_tool_tilt_x_has_changed(te)
            || libinput_event_tablet_tool_tilt_y_has_changed(te)) mask |= 4u;
        if (libinput_event_tablet_tool_rotation_has_changed(te)) mask |= 8u;
        if (libinput_event_tablet_tool_slider_has_changed(te)) mask |= 16u;
        if (libinput_event_tablet_tool_wheel_has_changed(te)) mask |= 32u;
        drm_tablet_send_axes(h, tool_idx, time, mask,
            drm_tablet_unit_u32(libinput_event_tablet_tool_get_pressure(te)),
            drm_tablet_unit_u32(libinput_event_tablet_tool_get_distance(te)),
            drm_tablet_deg_fixed(libinput_event_tablet_tool_get_tilt_x(te)),
            drm_tablet_deg_fixed(libinput_event_tablet_tool_get_tilt_y(te)),
            drm_tablet_deg_fixed(libinput_event_tablet_tool_get_rotation(te)),
            drm_tablet_slider_i32(libinput_event_tablet_tool_get_slider_position(te)),
            drm_tablet_deg_fixed(libinput_event_tablet_tool_get_wheel_delta(te)),
            libinput_event_tablet_tool_get_wheel_delta_discrete(te));
        mark_dirty(h);
        return;
    }
    case LIBINPUT_EVENT_TABLET_TOOL_TIP: {
        struct libinput_event_tablet_tool *te = libinput_event_get_tablet_tool_event(ev);
        struct libinput_tablet_tool *tool = libinput_event_tablet_tool_get_tool(te);
        int tool_idx = drm_tablet_tool_ensure(d, dev, tool);
        if (tool_idx < 0) return;
        int down = libinput_event_tablet_tool_get_tip_state(te) == LIBINPUT_TABLET_TOOL_TIP_DOWN;
        drm_tablet_tip_event(h, tool_idx, down, libinput_event_tablet_tool_get_time(te));
        mark_dirty(h);
        return;
    }
    case LIBINPUT_EVENT_TABLET_TOOL_BUTTON: {
        struct libinput_event_tablet_tool *te = libinput_event_get_tablet_tool_event(ev);
        struct libinput_tablet_tool *tool = libinput_event_tablet_tool_get_tool(te);
        int tool_idx = drm_tablet_tool_ensure(d, dev, tool);
        if (tool_idx < 0) return;
        int pressed = libinput_event_tablet_tool_get_button_state(te) == LIBINPUT_BUTTON_STATE_PRESSED;
        drm_tablet_button_event(h, tool_idx, libinput_event_tablet_tool_get_button(te),
                                pressed, libinput_event_tablet_tool_get_time(te));
        mark_dirty(h);
        return;
    }
    case LIBINPUT_EVENT_TABLET_PAD_BUTTON: {
        struct libinput_event_tablet_pad *pe = libinput_event_get_tablet_pad_event(ev);
        WmDrmTabletDev *slot = drm_tablet_dev_slot(d, dev, 1);
        if (slot != NULL && slot->pad_idx < 0) drm_tablet_register_device(d, dev);
        if (slot == NULL || slot->pad_idx < 0) return;
        uint32_t time = libinput_event_tablet_pad_get_time(pe);
        drm_tablet_pad_sync_mode(d, slot, pe, time);
        host_tablet_pad_enter(h, slot->pad_idx, time);
        int pressed = libinput_event_tablet_pad_get_button_state(pe) == LIBINPUT_BUTTON_STATE_PRESSED;
        uint32_t button = libinput_event_tablet_pad_get_button_number(pe);
        host_tablet_pad_button(h, slot->pad_idx, time, button, pressed);
        drm_queue_pad_binding(d, h, dev, button, pressed);
        mark_dirty(h);
        return;
    }
    case LIBINPUT_EVENT_TABLET_PAD_RING: {
        struct libinput_event_tablet_pad *pe = libinput_event_get_tablet_pad_event(ev);
        WmDrmTabletDev *slot = drm_tablet_dev_slot(d, dev, 1);
        if (slot != NULL && slot->pad_idx < 0) drm_tablet_register_device(d, dev);
        if (slot == NULL || slot->pad_idx < 0) return;
        uint32_t time = libinput_event_tablet_pad_get_time(pe);
        drm_tablet_pad_sync_mode(d, slot, pe, time);
        host_tablet_pad_enter(h, slot->pad_idx, time);
        drm_tablet_pad_ring_event(h, slot->pad_idx,
            (int)libinput_event_tablet_pad_get_ring_source(pe),
            libinput_event_tablet_pad_get_ring_position(pe), time);
        mark_dirty(h);
        return;
    }
    case LIBINPUT_EVENT_TABLET_PAD_STRIP: {
        struct libinput_event_tablet_pad *pe = libinput_event_get_tablet_pad_event(ev);
        WmDrmTabletDev *slot = drm_tablet_dev_slot(d, dev, 1);
        if (slot != NULL && slot->pad_idx < 0) drm_tablet_register_device(d, dev);
        if (slot == NULL || slot->pad_idx < 0) return;
        uint32_t time = libinput_event_tablet_pad_get_time(pe);
        drm_tablet_pad_sync_mode(d, slot, pe, time);
        host_tablet_pad_enter(h, slot->pad_idx, time);
        drm_tablet_pad_strip_event(h, slot->pad_idx,
            (int)libinput_event_tablet_pad_get_strip_source(pe),
            libinput_event_tablet_pad_get_strip_position(pe), time);
        mark_dirty(h);
        return;
    }
    default:
        return;
    }
}

static int drm_li_dispatch(int fd, uint32_t mask, void *data) {
    (void)fd;
    (void)mask;
    WmDrm *d = data;
    if (libinput_dispatch(d->li) != 0) return 0;
    struct libinput_event *ev;
    while ((ev = libinput_get_event(d->li)) != NULL) {
        drm_handle_input(d, ev);
        libinput_event_destroy(ev);
    }
    return 0;
}

/* --- device discovery ---------------------------------------------------- */

static uint32_t drm_card_name_ref(const char *sysname) {
    if (sysname == NULL) return 0u;
    if (strncmp(sysname, "card", 4) != 0) return 0u;
    if (sysname[4] == 0) return 0u;
    for (const char *p = sysname + 4; *p != 0; p++) {
        if (*p < '0' || *p > '9') return 0u;
    }
    return 1u;
}

static uint32_t drm_card_name_apply(int use_hook, const uint8_t *name, size_t len) {
    if (name == NULL) return 0u;
    if (use_hook && g_wmwl_drm_card_name != NULL) {
        return g_wmwl_drm_card_name(name, len) != 0u ? 1u : 0u;
    }
    char buf[64];
    size_t n = len < sizeof buf - 1u ? len : sizeof buf - 1u;
    memcpy(buf, name, n);
    buf[n] = 0;
    return drm_card_name_ref(buf);
}

static int drm_cstr_cmp_n(const char *a, const char *b, size_t cap) {
    for (size_t i = 0u; i < cap; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca != cb) return ca < cb ? -1 : 1;
        if (ca == 0u) return 0;
    }
    return 0;
}

static uint32_t drm_sort_paths_apply(int use_hook, uint8_t *buf, size_t buf_len,
                                     uint32_t stride, uint32_t count) {
    if (buf == NULL || stride == 0u || count == 0u) return 0u;
    if ((size_t)count * (size_t)stride > buf_len) return 0u;
    if (use_hook && g_wmwl_drm_sort_paths != NULL) {
        uint32_t got = g_wmwl_drm_sort_paths(buf, buf_len, stride, count);
        int sorted = got == count ? 1 : 0;
        for (uint32_t i = 1u; sorted && i < count; i++) {
            const char *a = (const char *)buf + (size_t)(i - 1u) * stride;
            const char *b = (const char *)buf + (size_t)i * stride;
            if (drm_cstr_cmp_n(a, b, stride) > 0) sorted = 0;
        }
        if (sorted) return count;
    }
    /* Insertion sort by NUL-terminated path field. */
    for (uint32_t a = 1u; a < count; a++) {
        uint32_t j = a;
        while (j > 0u) {
            uint8_t *prev = buf + (size_t)(j - 1u) * stride;
            uint8_t *cur = buf + (size_t)j * stride;
            if (drm_cstr_cmp_n((const char *)prev, (const char *)cur, stride) <= 0) break;
            for (size_t k = 0u; k < stride; k++) {
                uint8_t tmp = prev[k];
                prev[k] = cur[k];
                cur[k] = tmp;
            }
            j--;
        }
    }
    return count;
}

static int drm_egl_init(WmDrm *d) {
    d->egl_display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, d->gbm, NULL);
    if (d->egl_display == EGL_NO_DISPLAY) {
        d->egl_display = eglGetDisplay((EGLNativeDisplayType)d->gbm);
    }
    if (d->egl_display == EGL_NO_DISPLAY) return 0;
    EGLint major = 0, minor = 0;
    if (!eglInitialize(d->egl_display, &major, &minor)) {
        fprintf(stderr, "instantwm: DRM eglInitialize failed (err=0x%x)\n", eglGetError());
        d->egl_display = EGL_NO_DISPLAY;
        return 0;
    }
    if (!eglBindAPI(EGL_OPENGL_ES_API)) return 0;
    EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0,
        EGL_NONE,
    };
    EGLint ncfg = 0;
    if (!eglChooseConfig(d->egl_display, cfg_attr, NULL, 0, &ncfg) || ncfg <= 0) return 0;
    EGLConfig *configs = calloc((size_t)ncfg, sizeof *configs);
    if (!configs) return 0;
    EGLint capacity = ncfg;
    if (!eglChooseConfig(d->egl_display, cfg_attr, configs, capacity, &ncfg) || ncfg > capacity) {
        free(configs);
        return 0;
    }
    for (int i = 0; i < ncfg; i++) {
        EGLint format = 0;
        if (eglGetConfigAttrib(d->egl_display, configs[i], EGL_NATIVE_VISUAL_ID, &format)
            && (uint32_t)format == GBM_FORMAT_XRGB8888) {
            d->egl_config = configs[i];
            break;
        }
    }
    free(configs);
    if (!d->egl_config) return 0;
    EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    d->egl_context = eglCreateContext(d->egl_display, d->egl_config, EGL_NO_CONTEXT, ctx_attr);
    if (d->egl_context == EGL_NO_CONTEXT) return 0;
    return 1;
}

/* Opening the seat fd alone says nothing about display capability. Try
 * the next GPU if this one has no desktop head or no usable EGL surface. */
static int drm_prepare_card(WmDrm *d, int allow_headless) {
    (void)drmSetMaster(d->drm_fd);
    if (drmSetClientCap(d->drm_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0 ||
        drmSetClientCap(d->drm_fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0 ||
        !drm_discover(d, NULL)) return 0;
    int desktop = 0;
    for (int i = 0; i < d->conn_count; ++i)
        if (!d->conns[i].non_desktop && d->conns[i].crtc_index >= 0) desktop = 1;
    if ((!desktop && !allow_headless) || !drmIsMaster(d->drm_fd)) return 0;
    if (!drm_reset_state(d))
        fprintf(stderr, "instantwm: failed to reset DRM state on %s\n", d->drm_path);
    d->gbm = gbm_create_device(d->drm_fd);
    if (!d->gbm || !drm_egl_init(d)) return 0;
    return 1;
}

/* No modeset has been submitted. Release only our provisional resources,
 * without touching the CRTCs or the Wayland host's context. */
static void drm_discard_card(WmDrm *d) {
    for (int i = 0; i < d->out_count; ++i) drm_release_scanout(d, &d->outs[i]);
    d->out_count = d->crtc_count = d->conn_count = 0;
    if (d->egl_context != EGL_NO_CONTEXT) eglDestroyContext(d->egl_display, d->egl_context);
    if (d->egl_display != EGL_NO_DISPLAY) eglTerminate(d->egl_display);
    d->egl_context = EGL_NO_CONTEXT;
    d->egl_display = EGL_NO_DISPLAY;
    d->egl_config = NULL;
    if (d->gbm) gbm_device_destroy(d->gbm);
    d->gbm = NULL;
    drm_close_node(d, d->drm_fd);
    d->drm_fd = -1;
}

static int drm_card_paths(WmDrm *d, char paths[][PATH_MAX]) {
    struct udev_enumerate *en = udev_enumerate_new(d->udev);
    if (en == NULL) return -1;
    if (udev_enumerate_add_match_subsystem(en, "drm") < 0 || udev_enumerate_scan_devices(en) < 0) {
        udev_enumerate_unref(en);
        return -1;
    }
    int n = 0;
    struct udev_list_entry *entry;
    udev_list_entry_foreach(entry, udev_enumerate_get_list_entry(en)) {
        if (n >= WMDRM_MAX_DEVICES) break;
        const char *syspath = udev_list_entry_get_name(entry);
        struct udev_device *dev = udev_device_new_from_syspath(d->udev, syspath);
        if (dev == NULL) continue;
        const char *sysname = udev_device_get_sysname(dev);
        const char *node = udev_device_get_devnode(dev);
        const char *seat = udev_device_get_property_value(dev, "ID_SEAT");
        if (sysname != NULL && node != NULL && !strcmp(seat ? seat : "seat0", d->seat_name)
            && drm_card_name_apply(1, (const uint8_t *)sysname, strlen(sysname)) != 0u) {
            snprintf(paths[n], PATH_MAX, "%s", node);
            n++;
        }
        udev_device_unref(dev);
    }
    udev_enumerate_unref(en);
    (void)drm_sort_paths_apply(1, (uint8_t *)paths, (size_t)n * sizeof paths[0],
                               (uint32_t)sizeof paths[0], (uint32_t)n);
    return n;
}

static int drm_displaylink(int fd) {
    drmVersionPtr version = drmGetVersion(fd);
    if (!version) return 0;
    int match = version->name && (!strcmp(version->name, "evdi") || !strcmp(version->name, "udl"));
    drmFreeVersion(version);
    return match;
}

/* Match CRTCs in the card's private index space before appending assigned
 * heads to the shared layout. Only the renderer offers non-desktop leases. */
static void drm_append_heads(WmDrm *layout, const WmDrm *card, const char *path,
                             int importable, int displaylink) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    for (int i = 0; i < card->conn_count && layout->conn_count < WMDRM_MAX_OUTPUTS; ++i) {
        const WmDrmConn *source = &card->conns[i];
        if (source->crtc_index < 0 || source->non_desktop) continue;
        WmDrmConn *conn = &layout->conns[layout->conn_count++];
        *conn = *source;
        conn->importable = importable;
        conn->displaylink = displaylink;
        snprintf(conn->name, sizeof conn->name, "%.10s-%.20s", base, source->name);
        conn->crtc_index = layout->crtc_count;
        layout->crtcs[layout->crtc_count++] = card->crtcs[source->crtc_index];
    }
}

/* A reprobe borrows live descriptors. New ones are opened via the live
 * seat and closed on rollback. Removed descriptors stay open until their
 * buffers have been retired, so fd numbers cannot alias a new device. */
static void drm_close_unshared(WmDrm *seat, const WmDrm *from, const WmDrm *keep) {
    for (int i = 0; i < from->card_count; ++i) {
        int fd = from->cards[i].fd;
        int shared = 0;
        for (int j = 0; keep && j < keep->card_count; ++j)
            if (fd == keep->cards[j].fd) shared = 1;
        if (!shared) drm_close_node(seat, fd);
    }
}

static int drm_secondary_heads(WmDrm *seat, WmDrm *layout, const WmDrm *old,
                               char paths[][PATH_MAX], int count) {
    WmDrm *card = calloc(1, sizeof *card);
    if (!card) return 0;
    for (int i = 0; i < count && layout->card_count < WMDRM_MAX_OUTPUTS; ++i) {
        if (!strcmp(paths[i], seat->drm_path)) continue;
        int fd = -1;
        for (int j = 0; old && j < old->card_count; ++j)
            if (!old->cards[j].removed && !strcmp(paths[i], old->cards[j].path))
                fd = old->cards[j].fd;
        int borrowed = fd >= 0;
        if (!borrowed) fd = drm_open_node(seat, paths[i]);
        if (fd < 0) continue;
        memset(card, 0, sizeof *card);
        card->drm_fd = fd;
        (void)drmSetMaster(fd);
        card->legacy = drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0 ||
                       drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0;
        int previous = layout->conn_count;
        if (drmIsMaster(fd) && drm_discover(card, old)) {
            if (!borrowed && !drm_reset_state(card))
                fprintf(stderr, "instantwm: failed to reset DRM state on %s\n", paths[i]);
            uint64_t prime = 0;
            drmGetCap(fd, DRM_CAP_PRIME, &prime);
            drm_append_heads(layout, card, paths[i], (prime & DRM_PRIME_CAP_IMPORT) != 0,
                             drm_displaylink(fd));
        }
        if (layout->conn_count == previous) {
            if (!borrowed) drm_close_node(seat, fd);
            continue;
        }
        WmDrmCard *entry = &layout->cards[layout->card_count++];
        entry->fd = fd;
        snprintf(entry->path, sizeof entry->path, "%s", paths[i]);
    }
    free(card);
    return 1;
}

/* Prefer renderers with local heads. A machine docked with its internal
 * display off may have only secondary heads, so retry without that filter. */
static int drm_find_and_open_card(WmDrm *d) {
    char paths[WMDRM_MAX_DEVICES][PATH_MAX] = {0};
    int n = drm_card_paths(d, paths);
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < n; ++i) {
            int fd = drm_open_node(d, paths[i]);
            if (fd < 0) continue;
            d->drm_fd = fd;
            snprintf(d->drm_path, sizeof d->drm_path, "%s", paths[i]);
            if (!drm_displaylink(fd) && drm_prepare_card(d, pass) &&
                drm_secondary_heads(d, d, NULL, paths, n)) {
                drm_prepare_outputs(d, NULL, NULL);
                if (d->out_count && eglMakeCurrent(d->egl_display, d->outs[0].egl,
                                                   d->outs[0].egl, d->egl_context)) return 1;
            }
            drm_discard_card(d);
            drm_close_unshared(d, d, NULL);
            d->card_count = 0;
        }
    }
    return 0;
}

/* --- public entry points ------------------------------------------------- */

void wmwl_drm_close(uint64_t handle);

/* Tear everything down in ownership order: event sources, outputs (surfaces,
 * framebuffers, modes), input, EGL (handed to wmwl_close), GBM, DRM fd, seat,
 * udev. Safe on a partially initialized session. */
static void drm_teardown(WmDrm *d) {
    WmwlHost *h = &g_host;
    if (h->shortcut_timer) { wl_event_source_remove(h->shortcut_timer); h->shortcut_timer = NULL; }
    if (d->monitor_source) { wl_event_source_remove(d->monitor_source); d->monitor_source = NULL; }
    if (d->monitor) d->monitor = udev_monitor_unref(d->monitor);
    if (d->drm_source != NULL) { wl_event_source_remove(d->drm_source); d->drm_source = NULL; }
    if (d->li_source != NULL) { wl_event_source_remove(d->li_source); d->li_source = NULL; }
    if (d->seat_source != NULL) { wl_event_source_remove(d->seat_source); d->seat_source = NULL; }
    drm_lease_finish_all();
    drm_teardown_outputs(d);
    drm_close_unshared(d, d, NULL);
    d->card_count = 0;
    if (d->li != NULL) { libinput_unref(d->li); d->li = NULL; }
    if (h->open) {
        /* The per-output surfaces are gone; wmwl_close destroys the shared
         * context and terminates the EGL display. */
        h->egl_surface = EGL_NO_SURFACE;
        wmwl_close(host_handle());
    }
    if (d->gbm != NULL) { gbm_device_destroy(d->gbm); d->gbm = NULL; }
    if (d->drm_fd >= 0) { drm_close_node(d, d->drm_fd); d->drm_fd = -1; }
    if (d->seat != NULL) { libseat_close_seat(d->seat); d->seat = NULL; }
    if (d->udev != NULL) { udev_unref(d->udev); d->udev = NULL; }
    d->open = 0;
}


uint64_t wmwl_drm_open(const uint8_t *seat_name, size_t seat_len);
void wmwl_drm_close(uint64_t handle);
int32_t wmwl_drm_fd(uint64_t handle);
int32_t wmwl_drm_flush(uint64_t handle);
int32_t wmwl_drm_poll_event(uint64_t handle, WmwlEvent *ev);
int32_t wmwl_drm_screen(uint64_t handle, WmwlScreen *out);
uint32_t wmwl_drm_outputs(uint64_t handle, WmDrmOutput *out, size_t out_len);
uint32_t wmwl_drm_take_session_event(uint64_t handle);
uint32_t wmwl_drm_session_state(uint64_t handle);
int32_t wmwl_drm_repaint(uint64_t handle);
int32_t wmwl_drm_reprobe(uint64_t handle);
uint32_t wmwl_drm_input_devices(uint64_t handle, WmDrmInputDevice *out, size_t out_len);
int32_t wmwl_drm_input_config(uint64_t handle, uint32_t index, int32_t tap, int32_t natural, int32_t profile, int32_t speed_x1000, int32_t speed_set, int32_t left_handed);
int32_t wmwl_drm_lid_state(uint64_t handle);
int32_t wmwl_drm_set_output_enabled(uint64_t handle, uint32_t index, int32_t enabled);

uint64_t wmwl_drm_open(const uint8_t *seat_name, size_t seat_len) {
    if (g_drm.open) wmwl_drm_close(host_handle());
    drm_install_default_hooks();
    WmDrm *d = &g_drm;
    WmwlHost *h = &g_host;
    memset(d, 0, sizeof *d);
    d->open = 1;
    d->submit = drm_render;
    d->drm_fd = -1;
    d->egl_display = EGL_NO_DISPLAY;
    d->egl_context = EGL_NO_CONTEXT;
    d->lid = -1;
    char namebuf[256];
    const char *seat = cstr_arg(seat_name, seat_len, namebuf, sizeof namebuf);
    if (seat == NULL || seat[0] == 0) seat = "seat0";
    snprintf(d->seat_name, sizeof d->seat_name, "%s", seat);

    if (wmwl_open_headless_deferred(NULL, 0, 1280, 720) == 0) goto fail;
    h->egl_display = EGL_NO_DISPLAY;
    h->egl_context = EGL_NO_CONTEXT;
    h->egl_surface = EGL_NO_SURFACE;

    d->udev = udev_new();
    if (d->udev == NULL) goto fail;
    d->seat = libseat_open_seat(&drm_seat_listener, d);
    if (d->seat == NULL) goto fail;
    d->seat_fd = libseat_get_fd(d->seat);
    if (d->seat_fd < 0) goto fail;
    d->seat_source = wl_event_loop_add_fd(h->loop, d->seat_fd, WL_EVENT_READABLE,
                                         drm_seat_dispatch, d);
    if (d->seat_source == NULL) goto fail;
    /* Subscribe before enumeration so a dock arriving during EGL setup
     * is still observed by the first dispatch. */
    drm_watch_connectors(d);
    if (!drm_find_and_open_card(d)) goto fail;
    drm_relayout(d);
    h->egl_display = d->egl_display;
    h->egl_context = d->egl_context;
    h->egl_config = d->egl_config;
    h->egl_surface = d->outs[0].egl;
    if (!gl_init(h)) goto fail;
    dmabuf_register_for_card(h, d->drm_fd, d->drm_path);

    d->drm_source = wl_event_loop_add_fd(h->loop, d->drm_fd, WL_EVENT_READABLE,
                                        drm_fd_dispatch, d);
    if (d->drm_source == NULL) goto fail;

    d->li = libinput_udev_create_context(&drm_li_iface, d, d->udev);
    if (d->li == NULL) goto fail;
    if (libinput_udev_assign_seat(d->li, d->seat_name) != 0) goto fail;
    d->li_source = wl_event_loop_add_fd(h->loop, libinput_get_fd(d->li), WL_EVENT_READABLE,
                                       drm_li_dispatch, d);
    if (d->li_source == NULL) goto fail;
    h->shortcut_timer = wl_event_loop_add_timer(h->loop, shortcut_repeat, h);
    if (!h->shortcut_timer) goto fail;
    /* assign_seat queues initial devices without an fd readiness edge. */
    drm_li_dispatch(-1, 0, d);

    drm_relayout(d);
    drm_mark_all(d);
    child_env_apply(h);
    return host_handle();

fail:
    drm_teardown(d);
    return 0;
}

void wmwl_drm_close(uint64_t handle) {
    WmDrm *d = drm_of(handle);
    if (d == NULL) return;
    drm_teardown(d);
}

int32_t wmwl_drm_fd(uint64_t handle) {
    WmDrm *d = drm_of(handle);
    if (d == NULL) return -1;
    return wl_event_loop_get_fd(g_host.loop);
}

int32_t wmwl_drm_flush(uint64_t handle) {
    WmDrm *d = drm_of(handle);
    if (d == NULL) return 0;
    WmwlHost *h = host_of(handle);
    if (!h) return 0;
    if (!d->session_active) {
        wl_display_flush_clients(h->display);
        return 1;
    }
    return host_flush(h, d->submit);
}

int32_t wmwl_drm_poll_event(uint64_t handle, WmwlEvent *ev) {
    WmDrm *d = drm_of(handle);
    if (d == NULL || ev == NULL) return 0;
    WmwlHost *h = &g_host;
    /* Render once at runtime flush, after the queued input is applied. */
    host_pump_events(h);
    if (d->seat_event || d->hotplug_pending) return -2; /* drain before popping input */
    if (d->devices_changed) {
        d->devices_changed = 0;
        return -1; /* reapply Blood device rules before the first input */
    }
    while (pop_event(h, ev)) {
        if (ev->kind == WM_EVENT_TABLET_PAD_PRESS &&
            (ev->serial != d->input_generation || !d->session_active ||
             (h->session_lock && h->session_lock->active))) continue;
        return 1;
    }
    return 0;
}

int32_t wmwl_drm_screen(uint64_t handle, WmwlScreen *out) {
    WmDrm *d = drm_of(handle);
    if (d == NULL || out == NULL) return 0;
    out->width = d->width;
    out->height = d->height;
    return 1;
}

uint32_t wmwl_drm_outputs(uint64_t handle, WmDrmOutput *out, size_t out_len) {
    WmDrm *d = drm_of(handle);
    if (d == NULL) return 0;
    for (int i = 0; i < d->out_count; i++) {
        if ((size_t)i >= out_len) break;
        WmDrmOut *o = &d->outs[i];
        WmDrmConn *c = &d->conns[o->conn_index];
        memset(&out[i], 0, sizeof out[i]);
        snprintf((char *)out[i].name, sizeof out[i].name, "%s", c->name);
        out[i].connector = c->id;
        out[i].crtc = d->crtcs[o->crtc_index].id;
        out[i].x = o->x;
        out[i].y = o->y;
        out[i].width = (int32_t)o->width;
        out[i].height = (int32_t)o->height;
        out[i].refresh_mhz = (uint32_t)c->modes[c->mode_index].vrefresh * 1000u;
        out[i].enabled = o->enabled ? 1u : 0u;
        out[i].internal = c->internal ? 1u : 0u;
        out[i].mirrored = o->mirror.enabled;
        out[i].mode_count = (uint32_t)c->mode_count;
        out[i].transform = (uint32_t)(o->transform >= 0 && o->transform <= 7 ? o->transform : 0);
        out[i].scale_milli = (uint32_t)(o->scale_milli > 0 ? o->scale_milli : 1000);
    }
    return (uint32_t)d->out_count;
}

uint32_t wmwl_drm_take_session_event(uint64_t handle) {
    WmDrm *d = drm_of(handle);
    if (d == NULL) return 0;
    if (d->seat_event) {
        uint32_t kind = d->seat_event;
        d->seat_event = 0;
        return kind;
    }
    if (!d->hotplug_pending) return 0;
    d->hotplug_pending = 0;
    return WMDRM_SESSION_EVENT_HOTPLUG;
}

uint32_t wmwl_drm_session_state(uint64_t handle) {
    WmDrm *d = drm_of(handle);
    if (d == NULL) return 0;
    return d->session_active ? 1u : 0u;
}

int32_t wmwl_drm_repaint(uint64_t handle) {
    WmDrm *d = drm_of(handle);
    if (d == NULL) return 0;
    drm_mark_all(d);
    return 1;
}

int32_t wmwl_drm_reprobe(uint64_t handle) {
    WmDrm *d = drm_of(handle);
    if (d == NULL) return 0;
    if (!d->session_active) return 0;
    WmDrm *next = calloc(1, sizeof *next);
    if (!next) return 0;
    next->drm_fd = d->drm_fd;
    next->gbm = d->gbm;
    next->egl_display = d->egl_display;
    next->egl_config = d->egl_config;
    /* Revocation makes leased objects visible again for enumeration. */
    drm_lease_finish_all();
    uint32_t keep = 0;
    char paths[WMDRM_MAX_DEVICES][PATH_MAX] = {0};
    int count = drm_card_paths(d, paths);
    if (count < 0 || !drm_discover(next, d) ||
        !drm_secondary_heads(d, next, d, paths, count) ||
        !drm_prepare_outputs(next, d, &keep)) {
        drm_close_unshared(d, next, d);
        free(next);
        drm_lease_refresh();
        return 0;
    }
    int changed = keep != (1u << d->out_count) - 1 || next->out_count != d->out_count;
    if (changed) eglMakeCurrent(d->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    drm_retire_outputs(d, keep);
    drm_close_unshared(d, d, next);
    d->card_count = next->card_count;
    memcpy(d->cards, next->cards, sizeof d->cards);
    /* Transfer ownership once. The framebuffer cache stays keyed by GBM
     * surface and retirement has already removed obsolete entries. */
    d->conn_count = next->conn_count;
    d->crtc_count = next->crtc_count;
    d->out_count = next->out_count;
    memcpy(d->conns, next->conns, sizeof d->conns);
    memcpy(d->crtcs, next->crtcs, sizeof d->crtcs);
    memcpy(d->outs, next->outs, sizeof d->outs);
    free(next);
    drm_lease_refresh();
    if (changed && d->out_count) {
        drm_relayout(d);
        EGLSurface surface = d->outs[0].egl;
        if (eglMakeCurrent(d->egl_display, surface, surface, d->egl_context))
            g_host.egl_surface = surface;
    } else if (!d->out_count) {
        d->width = g_host.width = 0;
        d->height = g_host.height = 0;
    }
    WmwlEvent ev = event_new(WM_EVENT_RANDR_NOTIFY, 0);
    ev.w = d->width;
    ev.h = d->height;
    push_event(&g_host, ev);
    drm_mark_all(d);
    return 1;
}

uint32_t wmwl_drm_input_devices(uint64_t handle, WmDrmInputDevice *out, size_t out_len) {
    WmDrm *d = drm_of(handle);
    if (d == NULL) return 0;
    for (int i = 0; i < d->input_dev_count; i++) {
        if ((size_t)i >= out_len) break;
        struct libinput_device *dev = d->input_devs[i];
        memset(&out[i], 0, sizeof out[i]);
        snprintf((char *)out[i].sysname, sizeof out[i].sysname, "%s", libinput_device_get_sysname(dev));
        snprintf((char *)out[i].name, sizeof out[i].name, "%s", libinput_device_get_name(dev));
        out[i].caps = drm_caps_of(dev);
    }
    return (uint32_t)d->input_dev_count;
}

int32_t wmwl_drm_input_config(uint64_t handle, uint32_t index, int32_t tap, int32_t natural,
                              int32_t profile, int32_t speed_x1000, int32_t speed_set,
                              int32_t left_handed) {
    WmDrm *d = drm_of(handle);
    if (d == NULL) return 0;
    if ((index & 0x80000000u) != 0u) {
        return (int32_t)drm_touch_cfg_command(&d->touch_cfg, index, tap, natural,
                                              profile, speed_x1000, speed_set, left_handed);
    }
    if ((uint32_t)d->input_dev_count <= index) return 0;
    struct libinput_device *dev = d->input_devs[index];
    if (tap >= 0 && libinput_device_config_tap_get_finger_count(dev) > 0) {
        libinput_device_config_tap_set_enabled(
            dev, tap ? LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);
        libinput_device_config_tap_set_drag_enabled(
            dev, tap ? LIBINPUT_CONFIG_DRAG_ENABLED : LIBINPUT_CONFIG_DRAG_DISABLED);
    }
    if (natural >= 0 && libinput_device_config_scroll_has_natural_scroll(dev)) {
        libinput_device_config_scroll_set_natural_scroll_enabled(dev, natural);
    }
    if (profile >= 0 && libinput_device_config_accel_is_available(dev)) {
        libinput_device_config_accel_set_profile(
            dev, profile == 0 ? LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT
                                     : LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE);
    }
    if (speed_set && libinput_device_config_accel_is_available(dev)) {
        libinput_device_config_accel_set_speed(dev, (double)speed_x1000 / 1000.0);
    }
    if (left_handed >= 0 && libinput_device_config_left_handed_is_available(dev)) {
        libinput_device_config_left_handed_set(dev, left_handed);
    }
    return 1;
}

int32_t wmwl_drm_lid_state(uint64_t handle) {
    WmDrm *d = drm_of(handle);
    if (d == NULL) return -1;
    return d->lid;
}

uint32_t wmwl_drm_modes(uint64_t handle, uint32_t index, WmDrmModeInfo *out, size_t capacity) {
    WmDrm *d = drm_of(handle);
    if (!d || index >= (uint32_t)d->out_count || !out) return 0;
    WmDrmConn *connector = &d->conns[d->outs[index].conn_index];
    size_t count = (size_t)connector->mode_count;
    if (count > capacity) count = capacity;
    for (size_t i = 0; i < count; ++i) {
        drmModeModeInfo *mode = &connector->modes[i];
        out[i] = (WmDrmModeInfo){ .width = mode->hdisplay, .height = mode->vdisplay,
            .refresh_mhz = mode->vrefresh * 1000u, .index = (uint32_t)i,
            .preferred = !!(mode->type & DRM_MODE_TYPE_PREFERRED) };
    }
    return (uint32_t)count;
}

/* A blocking modeset replaces scanout only after the new framebuffer is
 * accepted. A pending flip still owns the old output, so drain it first. */
int32_t wmwl_drm_set_mode(uint64_t handle, uint32_t index, uint32_t mode_index) {
    WmDrm *d = drm_of(handle);
    if (!d || index >= (uint32_t)d->out_count) return 0;
    WmDrmOut *output = &d->outs[index];
    WmDrmConn *connector = &d->conns[output->conn_index];
    if (mode_index >= (uint32_t)connector->mode_count) return 0;
    if (mode_index == (uint32_t)connector->mode_index) return 1;
    if (!d->session_active || !output->enabled) return 0;
    if (output->flip_cookie) {
        struct pollfd fd = { .fd = d->drm_fd, .events = POLLIN };
        if (poll(&fd, 1, 100) <= 0 || !(fd.revents & POLLIN)) return 0;
        drm_fd_dispatch(fd.fd, 0, d);
        if (output->flip_cookie) return 0;
    }
    WmDrmOut next = { .in_use = 1, .enabled = 1, .dirty = 1,
        .conn_index = output->conn_index, .crtc_index = output->crtc_index,
        .x = output->x, .y = output->y, .transform = output->transform,
        .scale_milli = output->scale_milli, .mirror = output->mirror };
    if (!drm_allocate_scanout(d, &next, &connector->modes[mode_index])) return 0;
    EGLSurface previous = g_host.egl_surface;
    if (!eglMakeCurrent(d->egl_display, next.egl, next.egl, d->egl_context)) goto fail;
    g_host.egl_surface = next.egl;
    int previous_mode = connector->mode_index;
    connector->mode_index = (int)mode_index;
    if (!drm_submit_head(d, &g_host, &next)) {
        connector->mode_index = previous_mode;
        goto fail;
    }
    drm_release_scanout(d, output);
    *output = next;
    drm_mark_all(d);
    return 1;
fail:
    eglMakeCurrent(d->egl_display, previous, previous, d->egl_context);
    g_host.egl_surface = previous;
    drm_release_scanout(d, &next);
    return 0;
}

int32_t wmwl_drm_set_projection(uint64_t handle, uint32_t index, int32_t x, int32_t y,
                                 int32_t transform, uint32_t scale_milli, int32_t source_w,
                                 int32_t source_h, int32_t cover) {
    WmDrm *d = drm_of(handle);
    if (!d || index >= (uint32_t)d->out_count || transform < 0 || transform > 7 ||
        scale_milli == 0 || scale_milli > INT32_MAX) return 0;
    WmDrmOut *output = &d->outs[index];
    output->mirror = (WmwlMirror){ source_w > 0 && source_h > 0, source_w, source_h, cover };
    output->x = x;
    output->y = y;
    output->transform = transform;
    output->scale_milli = (int32_t)scale_milli;
    int64_t right = 0, bottom = 0;
    int found = 0;
    for (int i = 0; i < d->out_count; ++i) {
        const WmDrmOut *head = &d->outs[i];
        if (!head->enabled || head->mirror.enabled) continue;
        int swap = wmwl_transform_swaps(head->transform);
        int64_t width = swap ? head->height : head->width;
        int64_t height = swap ? head->width : head->height;
        int64_t scale = head->scale_milli > 0 ? head->scale_milli : 1000;
        int64_t r = head->x + (width * 1000 + scale - 1) / scale;
        int64_t b = head->y + (height * 1000 + scale - 1) / scale;
        if (!found || head->x < d->min_x) d->min_x = head->x;
        if (!found || head->y < d->min_y) d->min_y = head->y;
        if (!found || r > right) right = r;
        if (!found || b > bottom) bottom = b;
        found = 1;
    }
    if (!found) d->min_x = d->min_y = 0;
    right -= d->min_x;
    bottom -= d->min_y;
    g_host.width = d->width = right > INT32_MAX ? INT32_MAX : (int32_t)right;
    g_host.height = d->height = bottom > INT32_MAX ? INT32_MAX : (int32_t)bottom;
    drm_mark_all(d);
    return 1;
}

int32_t wmwl_drm_set_output_enabled(uint64_t handle, uint32_t index, int32_t enabled) {
    WmDrm *d = drm_of(handle);
    if (d == NULL) return 0;
    if ((uint64_t)index >= (uint64_t)d->out_count) return 0;
    WmDrmOut *o = &d->outs[index];
    if (enabled != 0) {
        if (o->enabled) return 1;
        o->enabled = 1;
        o->dirty = 1;
        drm_relayout(d);
        drm_mark_all(d);
        return 1;
    }
    if (!o->enabled) return 1;
    o->enabled = 0;
    // Disabling detaches the CRTC even if we still own its front buffer.
    o->needs_modeset = 1;
    o->dirty = 0;
    if (d->session_active &&
        drmModeSetCrtc(o->fd, d->crtcs[o->crtc_index].id, 0, 0, 0, NULL, 0, NULL) == 0)
        drm_retire_flip(o);
    drm_relayout(d);
    drm_mark_all(d);
    return 1;
}

/* --- Pure C entry points and live/fallback hooks for native tests ------- */

uint32_t wmwl_test_drm_match_crtcs(uint32_t crtc_count, uint32_t head_count,
    const uint32_t *cand_masks, size_t cand_masks_len,
    const int32_t *preferred, size_t preferred_len,
    int32_t *out, size_t out_len) {
    return drm_match_crtcs_apply(1, crtc_count, head_count,
                                 cand_masks, cand_masks_len,
                                 preferred, preferred_len, out, out_len);
}

uint32_t wmwl_test_drm_match_crtcs_fallback(uint32_t crtc_count, uint32_t head_count,
    const uint32_t *cand_masks, size_t cand_masks_len,
    const int32_t *preferred, size_t preferred_len,
    int32_t *out, size_t out_len) {
    return drm_match_crtcs_apply(0, crtc_count, head_count,
                                 cand_masks, cand_masks_len,
                                 preferred, preferred_len, out, out_len);
}

int32_t wmwl_test_drm_best_mode(const WmDrmModeInfo *modes, size_t modes_len, uint32_t count) {
    size_t n = (size_t)count < modes_len ? (size_t)count : modes_len;
    return drm_best_mode_apply(1, modes, n);
}

int32_t wmwl_test_drm_best_mode_fallback(const WmDrmModeInfo *modes, size_t modes_len, uint32_t count) {
    size_t n = (size_t)count < modes_len ? (size_t)count : modes_len;
    return drm_best_mode_apply(0, modes, n);
}

uint64_t wmwl_test_drm_relayout(const WmDrmRelayoutInput *in, size_t in_len,
                                uint32_t count, int32_t *out_x, size_t out_x_len) {
    size_t n = (size_t)count < in_len ? (size_t)count : in_len;
    return drm_relayout_apply(1, in, n, out_x, out_x_len);
}

uint64_t wmwl_test_drm_relayout_fallback(const WmDrmRelayoutInput *in, size_t in_len,
                                         uint32_t count, int32_t *out_x, size_t out_x_len) {
    size_t n = (size_t)count < in_len ? (size_t)count : in_len;
    return drm_relayout_apply(0, in, n, out_x, out_x_len);
}

int32_t wmwl_test_drm_lid_aggregate(uint32_t known_mask, uint32_t closed_mask) {
    return drm_lid_aggregate_check(1, known_mask, closed_mask);
}

int32_t wmwl_test_drm_lid_aggregate_fallback(uint32_t known_mask, uint32_t closed_mask) {
    return drm_lid_aggregate_check(0, known_mask, closed_mask);
}

int32_t wmwl_test_drm_connector_name(uint32_t type, uint32_t id, uint8_t *out, size_t cap) {
    if (out == NULL || cap == 0u) return -1;
    out[0] = 0;
    return drm_connector_name_write(1, type, id, (char *)out, cap);
}

int32_t wmwl_test_drm_connector_name_fallback(uint32_t type, uint32_t id, uint8_t *out, size_t cap) {
    if (out == NULL || cap == 0u) return -1;
    out[0] = 0;
    return drm_connector_name_write(0, type, id, (char *)out, cap);
}

uint32_t wmwl_test_drm_connector_internal(uint32_t type) {
    return drm_connector_internal_check(1, type);
}

uint32_t wmwl_test_drm_connector_internal_fallback(uint32_t type) {
    return drm_connector_internal_check(0, type);
}

uint32_t wmwl_test_drm_card_name(const uint8_t *name, size_t len) {
    return drm_card_name_apply(1, name, len);
}

uint32_t wmwl_test_drm_card_name_fallback(const uint8_t *name, size_t len) {
    return drm_card_name_apply(0, name, len);
}

int32_t wmwl_test_drm_extra_plane_resets(void) {
    WmDrmCrtc cr;
    memset(&cr, 0, sizeof cr);
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    if (!req) return 0;
    int ok = drm_add_extra_plane_resets(req, &cr) && drmModeAtomicGetCursor(req) == 0;
    cr.extra_plane_count = 2;
    cr.extra_planes[0] = (WmDrmPlaneReset){ .id = 11, .fb_prop = 21, .crtc_prop = 22 };
    cr.extra_planes[1] = (WmDrmPlaneReset){ .id = 12, .fb_prop = 23, .crtc_prop = 24 };
    ok = ok && drm_add_extra_plane_resets(req, &cr) && drmModeAtomicGetCursor(req) == 4;
    drmModeAtomicFree(req);
    return ok ? 1 : 0;
}

uint32_t wmwl_test_drm_sort_paths(uint8_t *paths, size_t paths_len, uint32_t stride, uint32_t count) {
    return drm_sort_paths_apply(1, paths, paths_len, stride, count);
}

uint32_t wmwl_test_drm_sort_paths_fallback(uint8_t *paths, size_t paths_len, uint32_t stride, uint32_t count) {
    return drm_sort_paths_apply(0, paths, paths_len, stride, count);
}

/* --- Tablet-v2 DRM translation test hooks ------------------------------- */

int32_t wmwl_test_drm_tablet_tool_type(uint32_t li_type) {
    return (int32_t)drm_tablet_tool_type_code(li_type);
}

uint32_t wmwl_test_drm_tablet_caps(uint32_t flags) {
    return drm_tablet_caps_mask_flags(flags & 1u, (flags >> 1u) & 1u,
        (flags >> 2u) & 1u, (flags >> 3u) & 1u, (flags >> 4u) & 1u, (flags >> 5u) & 1u);
}

int32_t wmwl_test_drm_tablet_unit(int32_t milli) {
    return (int32_t)drm_tablet_unit_u32((double)milli / 1000.0);
}

int32_t wmwl_test_drm_tablet_axis_coord(int32_t layout_x, int32_t layout_len, int32_t milli) {
    double x = 0.0, y = 0.0;
    drm_tablet_axis_point(layout_x, 0, layout_len, 2, (double)milli / 1000.0, 0.0, &x, &y);
    return (int32_t)(x >= 0.0 ? x + 0.5 : x - 0.5);
}

int32_t wmwl_test_drm_tablet_ring_angle(int32_t milli) {
    return (int32_t)drm_tablet_ring_angle_fixed((double)milli / 1000.0);
}

int32_t wmwl_test_drm_tablet_strip_position(int32_t milli) {
    return (int32_t)drm_tablet_strip_position_code((double)milli / 1000.0);
}

int32_t wmwl_test_drm_tablet_create_tool(int32_t tablet_idx, uint32_t li_type,
                                         uint64_t serial, uint64_t tool_id,
                                         uint32_t caps_flags) {
    (void)tablet_idx;
    uint32_t caps = drm_tablet_caps_mask_flags(caps_flags & 1u, (caps_flags >> 1u) & 1u,
        (caps_flags >> 2u) & 1u, (caps_flags >> 3u) & 1u, (caps_flags >> 4u) & 1u,
        (caps_flags >> 5u) & 1u);
    return host_tablet_tool_add(&g_host, drm_tablet_tool_type_code(li_type),
                                serial, tool_id, caps);
}

int32_t wmwl_test_drm_tablet_proximity(int32_t tool_idx, int32_t tablet_idx, int32_t inside,
                                       int32_t nx_milli, int32_t ny_milli,
                                       int32_t width, int32_t height, uint32_t time) {
    WmwlHost *h = &g_host;
    if (h->display == NULL) return 0;
    double x = 0.0, y = 0.0;
    drm_tablet_axis_point(0, 0, width, height, (double)nx_milli / 1000.0,
                          (double)ny_milli / 1000.0, &x, &y);
    h->pointer_x = x;
    h->pointer_y = y;
    if (inside) host_tablet_tool_proximity_in(h, tool_idx, tablet_idx, x, y, time);
    else host_tablet_tool_proximity_out(h, tool_idx, time);
    host_tablet_tool_frame(h, tool_idx, time);
    return 1;
}

int32_t wmwl_test_drm_tablet_axis(int32_t tool_idx, int32_t nx_milli, int32_t ny_milli,
                                  int32_t width, int32_t height, uint32_t time,
                                  uint32_t flags, int32_t pressure_milli,
                                  int32_t distance_milli, int32_t tilt_x, int32_t tilt_y,
                                  int32_t rotation_milli, int32_t slider_milli,
                                  int32_t wheel_milli, int32_t wheel_clicks) {
    WmwlHost *h = &g_host;
    if (h->display == NULL) return 0;
    double x = 0.0, y = 0.0;
    drm_tablet_axis_point(0, 0, width, height, (double)nx_milli / 1000.0,
                          (double)ny_milli / 1000.0, &x, &y);
    h->pointer_x = x;
    h->pointer_y = y;
    host_tablet_tool_motion(h, tool_idx, time, x, y);
    drm_tablet_send_axes(h, tool_idx, time, flags,
        drm_tablet_unit_u32((double)pressure_milli / 1000.0),
        drm_tablet_unit_u32((double)distance_milli / 1000.0),
        drm_tablet_deg_fixed((double)tilt_x),
        drm_tablet_deg_fixed((double)tilt_y),
        drm_tablet_deg_fixed((double)rotation_milli / 1000.0),
        drm_tablet_slider_i32((double)slider_milli / 1000.0),
        drm_tablet_deg_fixed((double)wheel_milli / 1000.0), wheel_clicks);
    return 1;
}

int32_t wmwl_test_drm_tablet_tip(int32_t tool_idx, int32_t down, uint32_t time) {
    if (g_host.display == NULL) return 0;
    drm_tablet_tip_event(&g_host, tool_idx, down, time);
    return 1;
}

int32_t wmwl_test_drm_tablet_button(int32_t tool_idx, uint32_t button, int32_t pressed,
                                    uint32_t time) {
    if (g_host.display == NULL) return 0;
    drm_tablet_button_event(&g_host, tool_idx, button, pressed, time);
    return 1;
}

int32_t wmwl_test_drm_tablet_pad_button(int32_t pad_idx, uint32_t button, int32_t pressed,
                                        uint32_t time) {
    if (g_host.display == NULL) return 0;
    host_tablet_pad_button(&g_host, pad_idx, time, button, pressed);
    return 1;
}

int32_t wmwl_test_drm_tablet_pad_ring(int32_t pad_idx, int32_t pos_milli, uint32_t time) {
    if (g_host.display == NULL) return 0;
    drm_tablet_pad_ring_event(&g_host, pad_idx, 2, (double)pos_milli / 1000.0, time);
    return 1;
}

int32_t wmwl_test_drm_tablet_pad_strip(int32_t pad_idx, int32_t pos_milli, uint32_t time) {
    if (g_host.display == NULL) return 0;
    drm_tablet_pad_strip_event(&g_host, pad_idx, 2, (double)pos_milli / 1000.0, time);
    return 1;
}

int32_t wmwl_test_drm_tablet_pad_mode(int32_t pad_idx, int32_t mode, uint32_t time) {
    if (g_host.display == NULL) return 0;
    host_tablet_pad_mode(&g_host, pad_idx, time, (uint32_t)mode);
    return 1;
}

/* --- Touch output mapping native test hooks ------------------------------ */

static struct {
    char id[WMDRM_TOUCH_RULE_KEY_MAX];
    char name[WMDRM_TOUCH_RULE_KEY_MAX];
    char output_name[WMDRM_TOUCH_RULE_KEY_MAX];
    uint32_t caps;
} g_test_touch_dev;

static void drm_test_copy_str(char *dst, size_t cap, const uint8_t *src, size_t len) {
    if (dst == NULL || cap == 0u) return;
    size_t n = len;
    if (n > cap - 1u) n = cap - 1u;
    if (src != NULL && n > 0u) memcpy(dst, src, n);
    dst[n] = 0;
}

static int32_t drm_test_milli(double value) {
    if (!isfinite(value)) return 0;
    double scaled = value * 1000.0;
    if (scaled >= 2147483647.0) return INT32_MAX;
    if (scaled <= -2147483648.0) return INT32_MIN;
    return (int32_t)llround(scaled);
}

static WmDrmTouchDevice drm_test_touch_device_of(void) {
    WmDrmTouchDevice dev;
    dev.id = g_test_touch_dev.id;
    dev.name = g_test_touch_dev.name;
    dev.caps = g_test_touch_dev.caps;
    dev.output_name = g_test_touch_dev.output_name;
    return dev;
}

/* Replace only KMS submission. Keep the real DRM flush path, protocol
 * objects and damage accounting so native tests can observe completion. */
static int test_submit_ok, test_submit_blocked, test_submit_calls;
static int test_submit_frame(WmwlHost *h) {
    test_submit_calls++;
    h->sync_blocked = test_submit_blocked;
    return test_submit_ok;
}

int32_t wmwl_test_drm_frame(uint64_t handle, int32_t active, int32_t dirty,
                            int32_t accepted, int32_t blocked, int32_t *out, size_t count) {
    WmwlHost *h = host_of(handle);
    if (!h || !g_test_drm_active || !out || count < 3) return 0;
    g_test_drm.session_active = active;
    test_submit_ok = accepted;
    test_submit_blocked = blocked;
    test_submit_calls = 0;
    h->dirty = dirty;
    h->sync_blocked = 0;
    uint32_t before = h->present_seq;
    if (!wmwl_drm_flush(handle)) return 0;
    out[0] = test_submit_calls;
    out[1] = h->present_seq - before;
    out[2] = h->dirty;
    return 1;
}

int32_t wmwl_test_drm_vt_keys(uint64_t handle) {
    WmDrm *d = drm_of(handle);
    WmwlHost *h = &g_host;
    if (d != &g_test_drm || !h->xkb_state) return 0;
    d->session_active = 1;
    drm_keyboard_event(d, h, 29, 1); /* left Ctrl */
    drm_keyboard_event(d, h, 56, 1); /* left Alt */
    if (drm_keyboard_event(d, h, 61, 1) != 3) return 0; /* F3 */
    d->session_active = 0;
    drm_release_keys(d, h);
    d->session_active = 1;
    drm_keyboard_event(d, h, 61, 0);
    drm_keyboard_event(d, h, 29, 0);
    drm_keyboard_event(d, h, 56, 0);
    drm_keyboard_event(d, h, 61, 1);
    drm_keyboard_event(d, h, 61, 0);
    const uint32_t expected[] = {29, 56, 29, 56, 61, 61};
    WmwlEvent event;
    for (int i = 0; i < 6; ++i) {
        uint32_t kind = (i < 2 || i == 4) ? WM_EVENT_KEY_PRESS : WM_EVENT_KEY_RELEASE;
        if (!pop_event(h, &event) || event.kind != kind || event.code != expected[i]) return 0;
        if (i == 4 && event.mods) return 0;
    }
    return !pop_event(h, &event) && !h->mods_depressed;
}

/* Exercise the actual binding queue without dereferencing a libinput device. */
int32_t wmwl_test_drm_pad_queue(uint64_t handle) {
    WmDrm *d = drm_of(handle);
    if (d != &g_test_drm) return 0;
    WmwlHost *h = &g_host;
    WmwlEvent event;
    WmwlSessionLock lock = { .active = 1 };
    struct libinput_device *device = (void *)&event;
    d->input_dev_count = 2;
    d->input_devs[1] = device;
    d->session_active = 1;
    drm_queue_pad_binding(d, h, device, 7, 0);
    drm_queue_pad_binding(d, h, device, 8, 1);
    int ok = wmwl_drm_poll_event(handle, &event) == 1 &&
             event.kind == WM_EVENT_TABLET_PAD_PRESS && event.mode == 1 && event.button == 8;
    drm_queue_pad_binding(d, h, device, 9, 1);
    ++d->input_generation;
    ok &= wmwl_drm_poll_event(handle, &event) == 0;
    drm_queue_pad_binding(d, h, device, 10, 1);
    d->session_active = 0;
    ok &= wmwl_drm_poll_event(handle, &event) == 0;
    d->session_active = 1;
    drm_queue_pad_binding(d, h, device, 11, 1);
    h->session_lock = &lock;
    ok &= wmwl_drm_poll_event(handle, &event) == 0;
    h->session_lock = NULL;
    d->input_devs[1] = NULL;
    d->input_dev_count = 0;
    return ok;
}

/* Model two pending flips, with the second head moving into slot zero.
 * Vary every KMS ownership condition independently and in combination. */
/* Two cards with intentionally identical kernel IDs. A replacement must
 * never borrow a head from the other card, even with an identical timing. */
int32_t wmwl_test_drm_secondary(void) {
    WmDrm *layout = calloc(1, sizeof *layout), *card = calloc(1, sizeof *card);
    if (!layout || !card) { free(layout); free(card); return 0; }
    card->conn_count = card->crtc_count = 1;
    card->crtcs[0] = (WmDrmCrtc){ .id = 17, .plane_id = 19 };
    card->conns[0] = (WmDrmConn){ .id = 12, .fd = 6, .mode_count = 1,
                                 .possible_crtcs = 1, .name = "HDMI-A-1" };
    drm_match_crtcs(card);
    drm_append_heads(layout, card, "/dev/dri/card1", 1, 0);
    card->conns[0].fd = 7;
    drm_append_heads(layout, card, "/dev/dri/card2", 0, 1);
    int ok = layout->conn_count == 2 && layout->crtc_count == 2 &&
             layout->conns[0].crtc_index == 0 && layout->conns[1].crtc_index == 1 &&
             !strcmp(layout->conns[0].name, "card1-HDMI-A-1") &&
             !strcmp(layout->conns[1].name, "card2-HDMI-A-1");
    layout->out_count = 2;
    layout->outs[0] = (WmDrmOut){ .fd = 6, .in_use = 1 };
    layout->outs[1] = (WmDrmOut){ .fd = 7, .in_use = 1, .conn_index = 1, .crtc_index = 1 };
    uint32_t keep = 0;
    ok &= drm_borrow_scanout(card, 0, layout, &keep) && keep == 2 && card->outs[0].fd == 7;
    card->conns[0].fd = 8;
    ok &= !drm_borrow_scanout(card, 0, layout, &keep);
    free(layout);
    free(card);

    uint8_t pixels[16] = {0};
    WmDrmCopy copy = { .pitch = 8, .pixels = pixels };
    const uint8_t source[] = {1,2,3,4, 5,6,7,8};
    const uint8_t expected[] = {7,6,5,255,0,0,0,0, 3,2,1,255,0,0,0,0};
    drm_copy_pixels(&copy, source, 1, 2);
    return ok && !memcmp(pixels, expected, sizeof pixels);
}

int32_t wmwl_test_drm_reconcile(uint32_t changes) {
    WmDrm *old = calloc(1, sizeof *old), *next = calloc(1, sizeof *next);
    if (!old || !next) { free(old); free(next); return -1; }
    old->out_count = old->conn_count = old->crtc_count = next->crtc_count = 2;
    old->outs[0] = (WmDrmOut){ .in_use = 1, .flip_cookie = 41 };
    old->outs[1] = (WmDrmOut){ .in_use = 1, .conn_index = 1, .crtc_index = 1,
                               .flip_cookie = 42, .scale_milli = 1500, .transform = 2 };
    old->conns[1].id = 12;
    old->conns[1].mode_count = 1;
    old->conns[1].modes[0].clock = 60000;
    old->crtcs[1].id = 23;
    old->crtcs[1].plane_id = 34;
    next->crtcs[0] = old->crtcs[1];
    WmDrmConn *conn = &next->conns[0];
    conn->id = 12;
    conn->crtc_index = drm_previous_controller(old, next, conn->id);
    conn->mode_count = 2;
    conn->modes[1] = old->conns[1].modes[0];
    if (changes & 1) conn->id++;
    if (changes & 2) next->crtcs[0].id++;
    if (changes & 4) next->crtcs[0].plane_id++;
    if (changes & 8) conn->modes[1].clock++;
    if (changes & 16) conn->lessee = 1;
    if (changes & 32) conn->non_desktop = 1;
    if (changes & 64) conn->fd++;
    if (changes & 128) conn->legacy = 1;
    uint32_t keep = 0;
    int borrowed;
    if (changes == 0) {
        next->conn_count = 1;
        borrowed = drm_prepare_outputs(next, old, &keep) && next->out_count == 1;
    } else borrowed = drm_borrow_scanout(next, 0, old, &keep);
    WmDrmOut *output = &next->outs[0];
    int valid = !drm_find_flip(next, 41) && !drm_find_flip(next, 0);
    if (borrowed) {
        valid &= keep == 2 && conn->mode_index == 1 && !output->enabled &&
                 output->scale_milli == 1500 && output->transform == 2 &&
                 output->conn_index == 0 && output->crtc_index == 0 &&
                 drm_find_flip(next, 42) == output &&
                 !drm_borrow_scanout(next, 0, old, &keep);
        output->pending = (void *)old;
        drm_retire_flip(output);
        drm_retire_flip(output);
        valid &= !drm_find_flip(next, 42) && output->front == (void *)old && !output->pending;
    } else valid &= !keep && !next->out_count && !drm_find_flip(next, 42);
    free(old);
    free(next);
    return valid ? borrowed : -1;
}

uint64_t wmwl_test_drm_touch_host_open(void) {
    memset(&g_test_drm, 0, sizeof g_test_drm);
    g_test_drm.open = 1;
    g_test_drm.submit = test_submit_frame;
    test_submit_ok = 1;
    test_submit_blocked = 0;
    g_test_drm.lid = 0;
    g_test_drm_active = 1;
    memset(&g_test_touch_dev, 0, sizeof g_test_touch_dev);
    g_test_touch_dev.caps = WMDRM_CAP_TOUCH;
    return host_handle();
}

void wmwl_test_drm_touch_host_close(void) {
    g_test_drm_active = 0;
    memset(&g_test_drm, 0, sizeof g_test_drm);
    memset(&g_test_touch_dev, 0, sizeof g_test_touch_dev);
}

int32_t wmwl_test_drm_touch_host_add_output(uint64_t handle,
    int32_t x, int32_t y, int32_t width, int32_t height,
    int32_t transform, int32_t scale_milli, int32_t enabled,
    const uint8_t *name, size_t name_len) {
    WmDrm *d = drm_of(handle);
    if (d == NULL || d->out_count >= WMDRM_MAX_OUTPUTS
        || d->conn_count >= WMDRM_MAX_OUTPUTS) return 0;
    if (d->crtc_count == 0) {
        memset(&d->crtcs[0], 0, sizeof d->crtcs[0]);
        d->crtcs[0].id = 0xC0000001u;
        d->crtc_count = 1;
    }
    WmDrmConn *c = &d->conns[d->conn_count];
    memset(c, 0, sizeof *c);
    c->id = 0xD0000001u + (uint32_t)d->conn_count;
    c->mode_count = 1;
    c->mode_index = 0;
    c->modes[0].hdisplay = (uint16_t)(width > 0 ? width : 1);
    c->modes[0].vdisplay = (uint16_t)(height > 0 ? height : 1);
    c->modes[0].vrefresh = 60u;
    c->crtc_index = 0;
    drm_test_copy_str(c->name, sizeof c->name, name, name_len);
    WmDrmOut *o = &d->outs[d->out_count];
    memset(o, 0, sizeof *o);
    o->in_use = 1;
    o->enabled = enabled != 0;
    o->conn_index = d->conn_count;
    o->crtc_index = 0;
    o->width = (uint32_t)(width > 0 ? width : 1);
    o->height = (uint32_t)(height > 0 ? height : 1);
    o->x = x;
    o->y = y;
    o->transform = (transform >= 0 && transform <= 7) ? transform : 0;
    o->scale_milli = scale_milli > 0 ? scale_milli : 1000;
    d->out_count++;
    d->conn_count++;
    int32_t right = x + (int32_t)o->width;
    int32_t bottom = y + (int32_t)o->height;
    if (right > d->width) d->width = right;
    if (bottom > d->height) d->height = bottom;
    return 1;
}

void wmwl_test_drm_touch_set_device(const uint8_t *id, size_t id_len,
    const uint8_t *name, size_t name_len, uint32_t caps,
    const uint8_t *output_name, size_t output_len) {
    drm_test_copy_str(g_test_touch_dev.id, sizeof g_test_touch_dev.id, id, id_len);
    drm_test_copy_str(g_test_touch_dev.name, sizeof g_test_touch_dev.name, name, name_len);
    drm_test_copy_str(g_test_touch_dev.output_name, sizeof g_test_touch_dev.output_name,
                      output_name, output_len);
    g_test_touch_dev.caps = caps;
}

int32_t wmwl_test_drm_touch_map(uint64_t handle, int32_t nx_milli, int32_t ny_milli,
                                int32_t *out, size_t out_len) {
    WmDrm *d = drm_of(handle);
    if (d == NULL || out == NULL || out_len < 2u) return 0;
    WmDrmTouchDevice dev = drm_test_touch_device_of();
    double x = 0.0, y = 0.0;
    if (!drm_touch_map_point(d, &dev, (double)nx_milli / 1000.0,
                             (double)ny_milli / 1000.0, &x, &y)) return 0;
    out[0] = drm_test_milli(x);
    out[1] = drm_test_milli(y);
    return 1;
}

int32_t wmwl_test_drm_touch_feed(uint64_t handle, int32_t down, int32_t slot,
                                 int32_t nx_milli, int32_t ny_milli) {
    WmDrm *d = drm_of(handle);
    if (d == NULL || g_host.display == NULL) return 0;
    WmDrmTouchDevice dev = drm_test_touch_device_of();
    uint32_t time = 1000u + (uint32_t)(slot >= 0 ? slot : 0);
    return drm_touch_deliver(d, &dev, down != 0, slot, time,
                             (double)nx_milli / 1000.0,
                             (double)ny_milli / 1000.0);
}

int32_t wmwl_test_drm_touch_point(int32_t slot, int32_t *out, size_t out_len) {
    if (out == NULL || out_len < 2u) return 0;
    for (int i = 0; i < WM_TOUCH_MAX_POINTS; i++) {
        const WmwlTouchPoint *pt = &g_host.touch_points[i];
        if (pt->active && pt->id == slot) {
            out[0] = drm_test_milli(pt->x);
            out[1] = drm_test_milli(pt->y);
            return 1;
        }
    }
    return 0;
}

int32_t wmwl_test_drm_touch_config_counts(uint64_t handle, int32_t *out, size_t out_len) {
    WmDrm *d = drm_of(handle);
    if (d == NULL || out == NULL || out_len < 2u) return 0;
    out[0] = d->touch_cfg.rule_count;
    out[1] = d->touch_cfg.output_count;
    return 1;
}

/* --- wp_drm_lease_v1 hardware bridge (TODO(hw): untested without KMS) ---- */

int wmwl_drm_lease_has_card(void) {
    return g_drm.open && g_drm.drm_fd >= 0;
}

/* wp_drm_lease_device_v1 requires an independent non-master description
 * of the KMS card. A dup of either our master or sync fd shares handles. */
int wmwl_drm_lease_discovery_fd(void) {
    WmDrm *d = &g_drm;
    if (!d->open || !d->session_active || d->drm_fd < 0 || !drmIsMaster(d->drm_fd)) return -1;
    int fd = open(d->drm_path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat card, opened;
    if (fstat(d->drm_fd, &card) != 0 || fstat(fd, &opened) != 0 ||
        card.st_rdev != opened.st_rdev || drmIsMaster(fd)) {
        close(fd);
        return -1;
    }
    return fd;
}

int32_t wmwl_drm_lease_connector_count(void) {
    if (!g_drm.open || g_drm.drm_fd < 0) return 0;
    return (int32_t)g_drm.conn_count;
}

int32_t wmwl_drm_lease_connector_info(int32_t index, uint32_t *id,
                                      char *name, size_t name_cap,
                                      char *desc, size_t desc_cap) {
    if (!g_drm.open || !g_drm.session_active || index < 0 || index >= g_drm.conn_count) return 0;
    WmDrmConn *c = &g_drm.conns[index];
    if (c->fd != g_drm.drm_fd || !c->non_desktop || c->lessee || c->crtc_index < 0 ||
        !g_drm.crtcs[c->crtc_index].plane_id) return 0;
    if (id != NULL) *id = c->id;
    if (name != NULL && name_cap > 0 && c->name[0] != 0) snprintf(name, name_cap, "%s", c->name);
    else if (name != NULL && name_cap > 0) snprintf(name, name_cap, "DRM-%u", c->id);
    if (desc != NULL && desc_cap > 0) snprintf(desc, desc_cap, "DRM connector %u", c->id);
    return 1;
}

int32_t wmwl_drm_lease_create(const uint32_t *connector_ids, uint32_t count, uint32_t *lessee_id) {
    if (lessee_id != NULL) *lessee_id = 0;
    if (!g_drm.open || g_drm.drm_fd < 0 || connector_ids == NULL || count == 0u) return -1;
    /* Lease only kernel-designated non-desktop heads. They never enter
     * compositor scanout and each has a dedicated CRTC and primary plane. */
    if (!g_drm.session_active || count > WMDRM_MAX_OUTPUTS ||
        (g_host.session_lock && g_host.session_lock->active)) return -1;
    uint32_t objects[WMDRM_MAX_OUTPUTS * 3];
    WmDrmConn *selected[WMDRM_MAX_OUTPUTS];
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; ++i) {
        int k = 0;
        while (k < g_drm.conn_count && g_drm.conns[k].id != connector_ids[i]) ++k;
        if (!wmwl_drm_lease_connector_info(k, NULL, NULL, 0, NULL, 0)) return -1;
        WmDrmConn *c = selected[i] = &g_drm.conns[k];
        WmDrmCrtc *crtc = &g_drm.crtcs[c->crtc_index];
        objects[n++] = c->id;
        objects[n++] = crtc->id;
        objects[n++] = crtc->plane_id;
    }
    uint32_t lid = 0;
    int fd = drmModeCreateLease(g_drm.drm_fd, objects, (int)n, O_CLOEXEC, &lid);
    if (fd < 0) {
        NESTED_DEBUG("drm lease create failed: %d\n", fd);
        return -1;
    }
    for (uint32_t i = 0; i < count; ++i) selected[i]->lessee = lid;
    if (lessee_id != NULL) *lessee_id = lid;
    return fd;
}

void wmwl_drm_lease_revoke(uint32_t lessee_id) {
    if (!g_drm.open || g_drm.drm_fd < 0 || lessee_id == 0u) return;
    if (drmModeRevokeLease(g_drm.drm_fd, lessee_id) != 0 && errno != ENOENT) return;
    for (int i = 0; i < g_drm.conn_count; i++)
        if (g_drm.conns[i].lessee == lessee_id) g_drm.conns[i].lessee = 0;
}


int32_t wmwl_test_drm_pointer_bounds(uint64_t handle) {
    WmDrm *d = drm_of(handle);
    if (!d || d != &g_test_drm || d->out_count != 2) return 0;
    drm_pointer_move(d, -3000, -3000);
    if (g_host.pointer_x != -1920 || g_host.pointer_y != -360) return 0;
    drm_pointer_move(d, 3000, 3000);
    return g_host.pointer_x == 1279 && g_host.pointer_y == 719 && d->outs[0].needs_modeset;
}
