/*
 * wayland_host.h - shared C ABI, host records and prototypes for the Wayland
 * backend.
 *
 * Why this file exists
 * --------------------
 * All Wayland protocol/backend hosts except the remaining core C bridge live in
 * Blood FFI modules (`backend/*_host.blood`). This header remains the shared
 * ABI contract between those hosts, the generated field accessors and the
 * native C protocol test clients. The backend owns two protocol connections
 * and the compositor state between them:
 *
 *   parent compositor  <--(client: host window, seat, EGL)-->  this process
 *   our clients        <--(server: wl_display + globals)----->  this process
 *
 * It is the nested-first counterpart of the Rust Smithay backend: a small
 * compositor that displays inside a host window instead of owning DRM. It is
 * deliberately not a port of the whole Smithay tree - only the protocols the
 * WM needs (compositor, subcompositor, shm, seat, output, xdg-shell,
 * layer-shell, data-device + primary selection, idle inhibit/notify, session
 * lock, screencopy) plus a GLES2 compositor and a compositor-drawn bar
 * overlay.
 *
 * Ownership / lifetime
 * --------------------
 * Single instance, single threaded: backend/wayland/core/core_host.blood owns the C-heap
 * WmwlHost in BLOOD_SLOT_CORE and the u64 handle returned by wmwl_open is a
 * pointer to it (non-zero on success). Protocol hosts keep their own C-heap
 * state in `BLOOD_SLOT_*` slots and access the shared host records through
 * generated field accessors (generated/wayland_host_fields_generated.blood).
 * wmwl_close releases every resource.
 *
 * Modes
 * -----
 * - nested:   wmwl_open creates a host window on $WAYLAND_DISPLAY (xdg-shell +
 *             wl_shm cursor + EGL/GLES2) and drives the event loop from it.
 * - headless: wmwl_open_headless creates the display and globals only, no host
 *             window and no GL. Used by tests (and by a future DRM port that
 *             would supply its own output backend). wmwl_selftest exercises the
 *             server side end to end in this mode.
 *
 * Conventions
 * -----------
 * - `[u8]`/`[u32]` arguments arrive as (pointer, length).
 * - Out parameters arrive as pointers to @repr(C) structs declared in
 *   backend/wayland/core/wayland.blood; keep both sides in sync.
 * - Functions returning int32 answer 1/0 (ok/failed) unless documented.
 *
 * Protocol sources
 * ----------------
 * protocols/xdg-shell.xml (from wayland-protocols) and protocols/wlr-layer-shell-unstable-v1.xml
 * (from wlroots) are vendored next to this file; the generated protocol
 * sources/headers are produced with:
 *
 *   wayland-scanner server-header protocols/xdg-shell.xml protocols/xdg-shell-server-protocol.h
 *   wayland-scanner client-header protocols/xdg-shell.xml protocols/xdg-shell-client-protocol.h
 *   wayland-scanner private-code  protocols/xdg-shell.xml protocols/xdg-shell-protocol.c
 *   wayland-scanner server-header protocols/wlr-layer-shell-unstable-v1.xml \
 *       protocols/wlr-layer-shell-unstable-v1-server-protocol.h
 *   wayland-scanner private-code  protocols/wlr-layer-shell-unstable-v1.xml \
 *       protocols/wlr-layer-shell-unstable-v1-protocol.c
 *
 * The client header is only used for the parent-side host window; the
 * interface symbols it declares are defined by protocols/xdg-shell-protocol.c.
 *
 * Known limitations (documented TODOs in place):
 * - No DRM/libinput session here; input comes from the parent seat only (the
 *   bare-metal session lives at the bottom of this file).
 * - Drag-and-drop icons are not composited and the drop is completed eagerly;
 *   the WM-owned selection covers the clipboard only (primary stays owned by
 *   clients).
 * - Client cursor surfaces: wl_pointer.set_cursor is supported for the main
 *   seat (ARGB/XRGB shm, solid and importable dmabuf cursor buffers, buffer
 *   scale/transform, viewporter source/destination, hotspot clamping,
 *   attach-offset decrement, subsurface trees, null hide, destroy/disconnect
 *   fallback, and host_cursor_rgba/cursor-session export including dmabuf
 *   readback). Capture snapshots remain logical while output captures are
 *   raw-oriented (see docs/architecture/PROTOCOLS.md).
 * - wl_surface buffer transforms are applied by the renderer (see wlrender).
 * - wl_shm formats are limited to ARGB8888/XRGB8888.
 * - No server-side decorations: the WM draws borders itself.
 * - XWayland (nested host): the XWM is a focused subset. No keyboard-grab
 *   protocol (zwp_xwayland_keyboard_grab_manager_v1), no X11 <-> Wayland
 *   drag-and-drop, a text-only eager clipboard bridge, and no XI2, tablet or
 *   touch forwarding from Xwayland. See the XWayland section for details.
 * - Extra compatibility globals are minimal implementations: xdg-decoration
 *   always answers client-side, text-input-v3 is a stub, xdg-toplevel-icon is
 *   accepted but not displayed, and fractional scaling only reaches clients
 *   that also have wp_viewporter (not advertised).
 * Module map
 * ----------
 *   backend/wayland/core/core_host.blood       core host: state, display/socket setup, event loop, output bind
 *   backend/wayland/hostwin/hostwin_host.blood    parent window side: registry, seat listeners, EGL host surface, cursor
 *   backend/wayland/surface/surface_host.blood    wl_surface/compositor/region plus subcompositor/subsurfaces
 *   backend/wayland/surface/xdg_host.blood        xdg-shell wm_base, surface, toplevel, popup, positioner
 *   backend/wayland/input/input_host.blood      xkb keymap/state, seat/keyboard/pointer, focus routing
 *   backend/wayland/input/input_ext_host.blood  relative pointer, constraints/warp, shortcuts inhibit, virtual input, tablet
 *   backend/wayland/touch/touch_host.blood      wl_touch delivery, pointer emulation, WM touch claim state
 *   backend/wayland/desktop/desktop_host.blood    layer-shell, idle inhibit/notify, session lock, screencopy
 *   backend/wayland/desktop/desktop_ext_host.blood presentation, viewporter, single-pixel, alpha, fifo, commit-timing, tearing, xdg-foreign/dialog/toplevel-drag
 *   backend/wayland/data/data_host.blood       data device manager: clipboard, primary selection and drag-and-drop
 *   backend/wayland/protocol/extra_host.blood      compatibility globals: decoration, activation, cursor-shape, fractional-scale, text-input, toplevel-icon
 *   backend/wayland/render/render_host.blood     wl_shm buffers, GLES2 scene renderer, capture FBO
 *   backend/wayland/render/bar_host.blood        compositor-drawn bar overlay: fonts/fallback faces, text and fill
 *   backend/x11/xwayland_host.blood   XWayland display reservation, XWM over xcb, xwayland-shell, clipboard bridge
 *   backend/common/window_host.blood     flat per-window ABI shared by Wayland surfaces, bars and X11 windows
 *   backend/drm/drm_host_impl.blood   DRM/KMS/GBM/EGL/libinput/seat bare-metal session host
 *   backend/wayland/tablet/tablet_host.blood     tablet-v2 manager/seat/tool/pad/ring/strip/dial host
 *   backend/wayland/surface/dmabuf_host.blood     linux-dmabuf/wl_drm/syncobj host
 *   backend/wayland/output/output_host.blood     wlr-output-management/power and output registry
 *   backend/wayland/desktop/workspace_host.blood  ext-workspace host
 *   backend/wayland/output/gamma_host.blood      wlr-gamma-control host
 *   testclients/wayland_tests.c   selftest and per-feature protocol tests (in-process clients)
 *   protocols/wayland_protocols.c           embedded generated protocol bindings (private code + server headers)
 */

#ifndef INSTANTWM_WAYLAND_HOST_H
#define INSTANTWM_WAYLAND_HOST_H

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <signal.h>

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <xcb/xcb.h>
#include <xcb/composite.h>

#include <linux/input.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#include <wayland-client.h>
#include <wayland-cursor.h>
#include <wayland-egl.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include <xkbcommon/xkbcommon.h>

#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
/* Protocol code generated by wayland-scanner from the vendored XMLs.
 * The client header is only used for the host-window side (xdg-shell);
 * the interface symbols it references are defined in protocols/xdg-shell-protocol.c. */
#include "protocols/xdg-shell-client-protocol.h"
#include "protocols/xdg-shell-server-protocol.h"
#include "protocols/wlr-layer-shell-unstable-v1-server-protocol.h"
#include "protocols/xwayland-shell-v1-server-protocol.h"
#include "protocols/xdg-decoration-unstable-v1-server-protocol.h"
#include "protocols/xdg-activation-v1-server-protocol.h"
#include "protocols/cursor-shape-v1-server-protocol.h"
#include "protocols/fractional-scale-v1-server-protocol.h"
#include "protocols/text-input-unstable-v3-server-protocol.h"
#include "protocols/xdg-toplevel-icon-v1-server-protocol.h"
/* Embedded protocol bindings (generated by wayland-scanner from the
 * vendored XMLs; kept inside this file because the package only compiles
 * the C sources it lists). Server-side interfaces only:
 *   wp_primary_selection_unstable_v1, zwp_idle_inhibit_manager_v1,
 *   ext_idle_notifier_v1, ext_session_lock_v1, zwlr_screencopy_manager_v1
 */
#include "protocols/wayland_protocols.h"

/* ------------------------------------------------------------------------- */
/* Wire structs shared with backend/wayland/core/wayland.blood (keep the two in sync)              */
/* ------------------------------------------------------------------------- */

typedef struct WmwlEvent {
    uint32_t kind;
    uint32_t win;
    int32_t x, y, w, h;
    uint32_t keysym;
    uint32_t code;      /* evdev code: keycode (keyboard), button (pointer) */
    uint32_t button;    /* raw evdev button code (pointer; see code) */
    uint32_t mods;      /* X11-style modifier mask */
    uint32_t mode;      /* sub-code, meaning depends on kind */
    uint64_t serial;
    int64_t data[4];
} WmwlEvent;
_Static_assert(sizeof(WmwlEvent) == 88u, "WmwlEvent layout");

typedef struct WmwlScreen {
    int32_t width, height;
} WmwlScreen;

typedef struct WmwlPoint {
    int32_t x, y;
} WmwlPoint;

typedef struct WmwlRect {
    int32_t x, y, w, h;
} WmwlRect;

/* Render policy outputs shared with backend/wayland/render/render_policy.blood. */
typedef struct WmwlRenderPoint {
    double x, y;
} WmwlRenderPoint;

typedef struct WmwlRenderSize {
    int32_t w, h;
} WmwlRenderSize;

/* Projection state mirrored by RenderProjection in backend/wayland/render/render_policy.blood;
 * only backend/wayland/render/render_host.blood updates it, through the Blood policy transitions. */
typedef struct RenderProjection {
    int active;
    int mirror;
    int32_t mode_w, mode_h;
    int32_t origin_x, origin_y;
    int32_t transform;
    double scale;
    double mirror_scale;
    double mirror_off_x, mirror_off_y;
    double mirror_src_x, mirror_src_y;
    double mirror_src_w, mirror_src_h;
    int base_clip;
    int32_t base_clip_x, base_clip_y, base_clip_w, base_clip_h;
} RenderProjection;

typedef struct RenderRawRect {
    double x0, y0, x1, y1;
} RenderRawRect;

/* backend/wayland/render/render_policy.blood action/result codes. */
enum {
    RENDER_SAMPLE_INVALID = 0,
    RENDER_SAMPLE_CACHED,
    RENDER_SAMPLE_DIRECT,
    RENDER_SAMPLE_PACKED,
};
enum {
    RENDER_FRAME_ACT_PRESENT = 1,
    RENDER_FRAME_ACT_CLEAR_PENDING = 2,
};
enum {
    RENDER_PRESENT_ACT_RETRY_DIRTY = 1,
    RENDER_PRESENT_ACT_SEND_DONE = 2,
    RENDER_PRESENT_ACT_RELEASE_BUFFER = 4,
    RENDER_PRESENT_ACT_EXT_PRESENTED = 8,
};

/* Test/diagnostic border query (WM-drawn border width + ARGB pixel). */
typedef struct WmwlBorderInfo {
    int32_t width;
    uint32_t argb;
} WmwlBorderInfo;

/* One layer surface's exclusive-zone reservation (edge bits 1 top, 2 bottom,
 * 4 left, 8 right). Mirrors WmwlReserve in backend/wayland/core/wayland.blood. */
typedef struct WmwlReserve {
    uint32_t edge;
    int32_t amount;
} WmwlReserve;

/* Raw reservation inputs of one mapped layer surface. The edge priority and
 * amount rule live in Blood (layer_reserve in backend/wayland/core/wayland.blood). Mirrors
 * WmwlLayerInfo there. */
typedef struct WmwlLayerInfo {
    uint32_t anchor;      /* edge bits: 1 top, 2 bottom, 4 left, 8 right */
    int32_t exclusive;    /* exclusive zone: >0 fixed, <0 surface size */
    int32_t w, h;         /* logical surface size */
    int32_t margin_top, margin_bottom, margin_left, margin_right;
    uint32_t connector_index;
} WmwlLayerInfo;

/* Layer-surface policy fields exchanged with backend/wayland/desktop/desktop_host_policy.blood.
 * Pointer fields, lists, buffers and role objects stay on WmwlSurface. */
typedef struct LayerHostState {
    int32_t sw, sh;
    int32_t configure_w, configure_h;
    uint32_t anchor;
    uint32_t kb_interactivity;
    uint32_t layer;
    uint32_t layer_configured;
    uint32_t configured;
    uint32_t layer_mapped;
    int32_t exclusive;
    int32_t margin_top, margin_right, margin_bottom, margin_left;
    int32_t sx, sy;
    uint32_t pad, pad2;
} LayerHostState;

/* Layer pending/configure/session-lock/screencopy policy records mirrored by
 * backend/wayland/desktop/desktop_layers.blood and backend/wayland/desktop/desktop_host_policy.blood. */
typedef struct LayerPendingState {
    uint32_t current, pending, has_pending, pad;
} LayerPendingState;
typedef struct LockSurfaceState {
    uint32_t serial, configured, pad, pad2;
} LockSurfaceState;
typedef struct ScreencopyFrameState {
    uint32_t used, pad;
} ScreencopyFrameState;
typedef struct ScreencopyRequestPlan {
    int32_t x, y, w, h;
    uint32_t stride, format, flags, overlay_cursor, buffer_done;
} ScreencopyRequestPlan;

/* One entry in the scene snapshot used by the Blood hit-test model. Kinds:
 * 0 bar, 1 layer, 2 toplevel, 3 popup. The mapped bits mirror the host's
 * visibility predicate (bit 0 wm_mapped, bit 1 layer_mapped, bit 2 has
 * buffer). Mirrors WmwlSceneItem in backend/wayland/core/wayland_scene.blood. */
typedef struct WmwlSceneItem {
    uint32_t id;
    uint32_t kind;
    uint32_t layer;      /* layer index for kind 1 */
    uint32_t order;      /* index in the host list, 0 = head */
    uint32_t role;
    uint32_t mapped;
    int32_t sx, sy, sw, sh;
    int32_t bw, bh;
} WmwlSceneItem;

enum {
    WM_SCENE_BAR = 0,
    WM_SCENE_LAYER,
    WM_SCENE_TOPLEVEL,
    WM_SCENE_POPUP,
};

enum {
    WM_SCENE_MAPPED_WM = 1u,
    WM_SCENE_MAPPED_LAYER = 2u,
    WM_SCENE_HAS_BUFFER = 4u,
};

/* One surface's observable commit state. The live C state machine in
 * backend/wayland/surface/surface_host.blood is the hot path; the pure model in backend/wayland/core/wayland_commit.blood
 * is cross-checked against snapshots of this record by the native test. */
typedef struct WmwlCommitSnapshot {
    uint32_t role;
    uint32_t buffer;           /* token: 0 none, 1.. test buffers */
    uint32_t held_prev;
    uint32_t pending_buffer;
    uint32_t attach_pending;
    uint32_t ever_committed;
    uint32_t map_requested;
    uint32_t wm_mapped;
    uint32_t drawable;
    uint32_t configured;
    uint32_t popup_configured;
    uint32_t popup_listed;
    uint32_t layer_mapped;
    uint32_t layer_configured;
    uint32_t xwl_serial_valid;
    uint32_t xwl_serial_pending_valid;
    uint32_t has_geometry;
    int32_t geo_x, geo_y, geo_w, geo_h;
    int32_t sx, sy, sw, sh;
    int32_t bw, bh;
} WmwlCommitSnapshot;

/* One surface in a popup-parent table used by the Blood popup-grab model.
 * `parent` and `popup_parent` are 1-based indices into the table (0 none). */
typedef struct WmwlPopupNode {
    uint32_t id;
    uint32_t role;
    uint32_t parent;
    uint32_t popup_parent;
} WmwlPopupNode;

typedef struct WmwlProps {
    uint32_t win;
    uint32_t parent;
    int32_t x, y, w, h;
    int32_t min_w, min_h, max_w, max_h;
    uint32_t flags;
    uint32_t pid;
    uint8_t title[256];
    uint8_t app_id[128];
    uint8_t startup_id[256];   /* XWayland _NET_STARTUP_ID / launch token context */
    uint32_t desktop_hint;     /* XWayland _NET_WM_DESKTOP value when present */
    int32_t base_width, base_height, width_inc, height_inc;
} WmwlProps;

/* Output wire record mirrored by WmwlOutput in backend/wayland/core/wayland.blood. */
typedef struct WmwlOutput {
    uint8_t name[32];
    int32_t x, y, w, h;
    uint8_t connected;
    uint8_t active;
    uint8_t primary;
    uint8_t pad;
    uint32_t refresh_milli;
    int32_t transform;     /* wl_output_transform 0..7 */
    uint32_t scale_milli;
} WmwlOutput;

/* Event kinds mirror the X11 WM_EVENT_* vocabulary (see backend/wayland/core/wayland.blood). */
enum {
    WM_EVENT_NONE = 0,
    WM_EVENT_BUTTON_PRESS = 1,
    WM_EVENT_BUTTON_RELEASE = 2,
    WM_EVENT_MOTION = 3,
    WM_EVENT_KEY_PRESS = 4,
    WM_EVENT_KEY_RELEASE = 5,
    WM_EVENT_MAP_REQUEST = 6,
    WM_EVENT_CONFIGURE_REQUEST = 7,
    WM_EVENT_DESTROY_NOTIFY = 8,
    WM_EVENT_UNMAP_NOTIFY = 9,
    WM_EVENT_PROPERTY_NOTIFY = 10,
    WM_EVENT_CLIENT_MESSAGE = 11,
    WM_EVENT_FOCUS_IN = 12,
    WM_EVENT_FOCUS_OUT = 13,
    WM_EVENT_ENTER = 14,
    WM_EVENT_LEAVE = 15,
    WM_EVENT_EXPOSE = 16,
    WM_EVENT_MAPPING_NOTIFY = 17,
    WM_EVENT_RANDR_SCREEN_CHANGE = 18,
    WM_EVENT_RANDR_NOTIFY = 19,
    WM_EVENT_RAW_MOTION = 20,
    /* Touch down/up shared by nested parent touch and DRM/libinput touch.
     * WM_EVENT_TOUCH_BEGIN focuses the touched window in the runtime. */
    WM_EVENT_TOUCH_BEGIN = 21,
    WM_EVENT_TOUCH_END = 22,
    WM_EVENT_TABLET_PAD_PRESS = 23,
    WM_EVENT_HOST_CLOSED = 24,
    WM_EVENT_OUTPUTS_APPLIED = 25,
    WM_EVENT_COMMITTED_SIZE = 26, /* x/y previous size, w/h displayed size, mode far edges */
};

/* Client-message sub-kinds carried in WmwlEvent.data[0] (mirror backend/wayland/core/wayland.blood). */
#define WM_CLIENT_MSG_NET_WM_MOVERESIZE 7u

/* Props flags (WM_PROP_* in backend/wayland/core/wayland.blood). */
enum {
    WM_PROP_MAPPED = 1u,
    WM_PROP_CONFIGURED = 2u,
    WM_PROP_FULLSCREEN = 4u,
    WM_PROP_MAXIMIZED = 8u,
    WM_PROP_TRANSIENT = 16u,
    WM_PROP_ACTIVATED = 32u,
    WM_PROP_DIALOG = 64u,
    WM_PROP_HAS_DESKTOP = 128u,
    WM_PROP_URGENT = 256u,
};

/* Property ids carried in WmwlEvent.mode for WM_EVENT_PROPERTY_NOTIFY. */
enum {
    WM_PROP_ID_TITLE = 1,
    WM_PROP_ID_APP_ID = 2,
    WM_PROP_ID_PARENT = 3,
    WM_PROP_ID_SIZE = 4,
    WM_PROP_ID_ICON = 5,
    WM_PROP_ID_HINTS = 6,
};

/* Configure-request kinds carried in WmwlEvent.mode. */
enum {
    WM_CONFIGURE_FULLSCREEN = 1,
    WM_CONFIGURE_MAXIMIZE = 2,
    WM_CONFIGURE_MINIMIZE = 3,
};

/* Roles a wl_surface can have. */
enum {
    WM_ROLE_NONE = 0,
    WM_ROLE_TOPLEVEL,
    WM_ROLE_POPUP,
    WM_ROLE_LAYER,
    WM_ROLE_SUBSURFACE,
    WM_ROLE_LOCK,
    WM_ROLE_CURSOR,   /* granted by wl_pointer.set_cursor */
};

#define WM_EVENT_CAP 1024
#define WM_KEY_STATE_CAP 1024
/* Bound client buffer dimensions/pixels so adversarial stride/size values
 * cannot overflow upload math or force huge allocations. */
#define WM_MAX_BUFFER_DIM 8192
#define WM_MAX_BUFFER_PIXELS 33554432LL
#define WM_MAX_OUTPUT_DIM 16384
#define WM_MAX_OUTPUT_SCALE 1024
#define WM_MAX_BARS 16
/* Font fallback caches: faces resolved per codepoint, and codepoints known
 * to be covered by no installed font (both bounded, FIFO eviction). */
#define WM_FALLBACK_FACES 16
#define WM_NOMATCH_CPS 64

/* ------------------------------------------------------------------------- */
/* Structures                                                                 */
/* ------------------------------------------------------------------------- */

typedef struct WmwlHost WmwlHost;
typedef struct WmwlSurface WmwlSurface;
typedef struct WmwlBuffer WmwlBuffer;
/* Completed where their protocol machinery lives; the host only holds
 * pointers and lists to them. */
typedef struct WmwlDataSource WmwlDataSource;
typedef struct WmwlSessionLock WmwlSessionLock;

/* One parent-compositor output tracked by backend/wayland/hostwin/hostwin_host.blood. Exposed for the
 * production membership/scale helpers so native tests can drive them without
 * a live parent display. */
typedef struct WmwlParentOutput {
    struct wl_list link;
    WmwlHost *host;
    struct wl_output *proxy;
    uint32_t name;
    int32_t scale;
    int entered;
} WmwlParentOutput;
_Static_assert(sizeof(WmwlParentOutput) == 48u, "WmwlParentOutput layout");

typedef struct WmwlShmPool {
    int refs;      /* 1 for the resource + 1 per live buffer */
    void *data;
    size_t size;   /* current server mapping size (not the backing file size) */
    int fd;        /* dup of the client fd; never truncated on resize */
} WmwlShmPool;

/* Buffer kinds: a shm pool mapping, an imported linux-dmabuf plane set, or
 * the colour-only wp_single_pixel_buffer_v1. */
enum {
    WM_BUF_SHM = 0,
    WM_BUF_DMABUF,
    WM_BUF_SOLID,
};

/* Texture draw modes passed to draw_quad/draw_quad_uv (u_mode in the
 * fragment shader). 1/2 swap red and blue because those textures are BGRX in
 * memory; 3/4 sample EGLImage dmabuf textures, which are already RGBA. Even
 * modes treat the buffer as opaque. */
enum {
    WM_DRAW_SOLID = 0,
    WM_DRAW_SWAP = 1,
    WM_DRAW_SWAP_OPAQUE = 2,
    WM_DRAW_RGBA = 3,
    WM_DRAW_RGBA_OPAQUE = 4,
};

struct WmwlBuffer {
    struct wl_resource *resource;
    WmwlShmPool *pool;
    int kind;                 /* WM_BUF_* */
    int32_t offset;           /* byte offset into the pool's mapping */
    int32_t w, h, stride;
    uint32_t format;
    /* dmabuf planes (fds owned by this buffer, closed on destroy) */
    uint64_t modifier;
    int nplanes;
    int plane_fd[4];
    uint32_t plane_offset[4];
    uint32_t plane_stride[4];
    EGLImageKHR egl_image;
    /* single-pixel-buffer */
    uint32_t solid_argb;
    int busy;                 /* attached to a surface: a release is owed */
    WmwlSurface *attached_to;
    GLuint tex;
    int tex_valid;
    /* wl_shm damage waiting to be uploaded into the cached texture, in
     * buffer pixels. Texture cache updates are tracked separately from
     * tex_valid so shm clients can upload only changed regions. */
    struct WmwlRegionRect *shm_damage_rects;
    int shm_damage_count;
    int shm_damage_cap;
    int shm_damage_full;
    struct wl_list link;       /* host->buffers */
};


/* A wl_region's rectangle list (input regions, pointer confinement). */
typedef struct WmwlRegionRect {
    int32_t x, y, w, h;
} WmwlRegionRect;

typedef struct WmwlRegion {
    int count, cap;
    WmwlRegionRect *rects;
} WmwlRegion;

/* Explicit-sync state shared with backend/wayland/surface/dmabuf_policy.blood. The modeled
 * prefix mirrors DmabufSyncState field for field; syncobj_res holds the live
 * resource pointer (0/null when no syncobj surface object is attached). The
 * policy padding stores the host eventfd plus one. acquire_source owns the
 * Wayland watch or fallback retry timer. */
typedef struct WmwlSyncState {
    struct wl_resource *syncobj_res;
    uint64_t acquire_point;
    uint64_t release_point;
    uint64_t pending_acquire_point;
    uint64_t pending_release_point;
    int32_t acquire_handle;
    int32_t release_handle;
    int32_t pending_acquire_handle;
    int32_t pending_release_handle;
    uint32_t acquire_set;
    uint32_t acquire_blocked;
    uint32_t release_set;
    uint32_t pending_acquire_set;
    uint32_t pending_release_set;
    uint32_t acquire_fd_plus_one;
    struct wl_event_source *acquire_source;
} WmwlSyncState;

/* One xdg_positioner's state (see the pure solver in the xdg section). */
typedef struct WmwlPositioner {
    int32_t width, height;
    int32_t anchor_x, anchor_y, anchor_w, anchor_h;
    uint32_t anchor, gravity, constraint;
    int32_t offset_x, offset_y;
    int32_t parent_w, parent_h;
    uint32_t parent_configure;
    int reactive;
} WmwlPositioner;

/* Session lock state. Defined here because the renderer draws lock surfaces
 * instead of the normal scene while a lock is active. */
typedef struct WmwlLockSurface {
    struct wl_resource *resource;
    struct wl_list link;
    WmwlSurface *surface;
    uint32_t connector_index;
    uint32_t logical_width;
    uint32_t logical_height;
    uint32_t serial;
    int configured;
} WmwlLockSurface;

struct WmwlSessionLock {
    struct wl_resource *resource;
    struct wl_list surfaces; /* WmwlLockSurface, one per output */
    int active;
};

/* Keep in sync with XwlSurfaceAssocState in backend/x11/xwayland_xwm.blood. */
typedef struct XwlSurfaceAssocState {
    uint64_t serial;
    uint64_t pending;
    uint32_t valid;
    uint32_t pending_valid;
} XwlSurfaceAssocState;

struct WmwlSurface {
    struct wl_resource *resource;
    WmwlHost *host;
    struct wl_list link;       /* host->surfaces */

    uint32_t id;
    int role;
    /* zwp_input_popup_surface_v2 owns this surface's role. */
    int input_popup_role;

    WmwlBuffer *buffer;       /* attached, holds the busy ref */
    int32_t bw, bh;           /* buffer size */
    int32_t buffer_scale;
    int32_t buffer_transform; /* wl_output_transform, 0..7 (stored, rendering TODO) */
    int buffer_scale_pending_valid, buffer_transform_pending_valid;
    int32_t buffer_scale_pending, buffer_transform_pending;
    /* wl_surface.set_input_region: double-buffered. Unset means infinite;
     * an explicit region with zero rectangles rejects all input events. */
    int input_region_set;
    int input_count;
    WmwlRegionRect *input_rects;
    int input_pending;
    int input_pending_set;
    int input_pending_count;
    WmwlRegionRect *input_pending_rects;
    /* wl_surface.set_opaque_region: double-buffered in surface-local
     * coordinates. A surface whose committed opaque region fully covers its
     * rendered content is composited as opaque (alpha channel ignored). */
    int opaque_region_set;
    int opaque_count;
    WmwlRegionRect *opaque_rects;
    int opaque_pending;
    int opaque_pending_set;
    int opaque_pending_count;
    WmwlRegionRect *opaque_pending_rects;
    /* wl_surface.damage / damage_buffer pending rectangles. Damage is
     * double-buffered: requests accumulate into these lists until commit,
     * and synchronized subsurface commits carry copies in sub_cached_*. */
    WmwlRegionRect *damage_surface_pending;
    int damage_surface_pending_count;
    int damage_surface_pending_cap;
    int damage_surface_pending_full;
    WmwlRegionRect *damage_buffer_pending;
    int damage_buffer_pending_count;
    int damage_buffer_pending_cap;
    int damage_buffer_pending_full;
    WmwlRegionRect *sub_cached_damage_surface;
    int sub_cached_damage_surface_count;
    int sub_cached_damage_surface_cap;
    int sub_cached_damage_surface_full;
    WmwlRegionRect *sub_cached_damage_buffer;
    int sub_cached_damage_buffer_count;
    int sub_cached_damage_buffer_cap;
    int sub_cached_damage_buffer_full;

    int32_t sx, sy, sw, sh;    /* WM geometry (logical pixels) */
    int layout_assigned; /* WM has supplied a toplevel size this mapping */
    int32_t configure_w, configure_h;
    uint32_t configure_serial;
    /* Sent but not yet acknowledged xdg-surface configure serials. Every
     * serial we sent must stay valid until the client acks it (layout
     * animations can send many configures before a busy client acks), and
     * each serial may only be acked once. */
    uint32_t *configure_serials;
    int configure_serial_count;
    int configure_serial_capacity;
    int configured;           /* acked at least one configure */
    int ever_committed;
    int map_requested;
    int pending_fullscreen;
    int wm_mapped;
    int wm_presentation_hidden; /* off-tag presentation hide, not a protocol unmap */
    int wm_minimized; /* WM hide retains foreign handles for restore. */
    int drawable;             /* buffer attached while wm-mapped */
    int pending_detach;       /* FIFO or commit timer holds a NULL attach */
    int committed_content;    /* survives attach, off-tag hide and minimize */
    int destroy_emitted;

    /* xdg_surface.set_window_geometry: the client-visible bounds inside its
     * buffer, in surface-local coordinates. Double-buffered like every other
     * surface state: set_window_geometry fills the pending fields and commit
     * applies them. Composition offsets by (geo_x, geo_y) so the window's
     * top-left lands on the WM rect, and the WM sees geo_w x geo_h as the
     * window's logical size (bar titles, props) instead of the raw buffer. */
    int has_geometry;
    int32_t geo_x, geo_y, geo_w, geo_h;
    int geo_pending_valid;
    int32_t geo_pending_x, geo_pending_y, geo_pending_w, geo_pending_h;

    struct wl_list frame_callbacks;
    struct wl_list subsurfaces; /* children (WM_ROLE_SUBSURFACE) */
    struct wl_list link_sub;    /* sibling list of the parent */

    /* xdg roles */
    struct wl_resource *xdg_surface;
    struct wl_resource *xdg_toplevel;
    struct wl_resource *xdg_popup;
    struct wl_resource *layer_surface;
    /* wl_subsurface role object (may outlive an already destroyed wl_surface;
     * its user_data is cleared on surface free so later requests are inert). */
    struct wl_resource *subsurface_res;

    char *title;
    char *app_id;
    /* DESKTOP_STARTUP_ID carried by the xdg-activation token that activated
     * this surface (empty when none); exposed via wmwl_window_launch_meta. */
    uint8_t startup_id[128];
    uint32_t parent_id;
    int state_fullscreen, state_maximized_v, state_maximized_h, state_activated;
    int state_tiled;
    int32_t min_w, min_h, max_w, max_h;

    /* stacking */
    struct wl_list link_stack; /* host->stack (toplevels) */
    int in_stack;
    uint32_t pending_layer_plus_one; /* zero when no set_layer is pending */
    uint32_t layer_connector_index;
    uint32_t layer_auto_width;
    uint32_t layer_auto_height;
    uint32_t layer_reservation_dirty;
    struct wl_list link_popup;  /* host->popups */
    struct wl_list link_layer;  /* host->layers[layer] */
    uint32_t layer;
    uint32_t anchor;
    int32_t margin_top, margin_right, margin_bottom, margin_left;
    int32_t exclusive;
    uint32_t kb_interactivity;
    int layer_configured;
    int layer_mapped;

    /* popup */
    int32_t popup_x, popup_y, popup_w, popup_h;
    WmwlSurface *popup_parent;   /* toplevel, layer or parent popup */
    WmwlSurface *popup_grab_parent; /* previous grabbing popup in a nested chain */
    WmwlPositioner positioner;   /* copied at get_popup / reposition */
    int popup_grabbed;
    int popup_configured;

    /* subsurface
     * wl_subsurface position/stacking state is pending until the parent's
     * state is applied: the committed child list (subsurfaces, bottom to top)
     * is rebuilt from sub_pending_children; sub_parent_below counts committed
     * children below the parent surface (children may also sit below it).
     * Synchronized (or recursively synchronized) children cache their commit
     * state in the sub_cached_* fields and apply it when the parent applies
     * state (see backend/wayland/surface/surface_host.blood). */
    WmwlSurface *parent;
    int32_t sub_x, sub_y;
    int32_t sub_pending_x, sub_pending_y;
    int sub_position_pending;
    int sub_sync_mode;             /* direct mode flag: initial synchronized */
    int sub_pending_listed;        /* in parent->sub_pending_children */
    int sub_committed_listed;      /* in parent->subsurfaces */
    struct wl_list link_sub_pending;
    struct wl_list sub_pending_children; /* pending order, bottom to top */
    int32_t sub_pending_below;     /* pending children below this parent */
    int32_t sub_parent_below;      /* committed children below this parent */

    /* Staged attach for a subsurface (role known at request time). Buffers
     * referenced here are kept alive by buffer_surface_referenced. */
    int sub_pending_attach_valid;
    WmwlBuffer *sub_pending_attach_buffer;
    int sub_pending_transform_valid;
    int32_t sub_pending_transform;
    int sub_pending_scale_valid;
    int32_t sub_pending_scale;

    /* Cached wl_surface.commit state of an effectively synchronized
     * subsurface, applied when the parent state is applied (or on set_desync
     * once the parent chain is desynchronized). */
    int sub_cached_valid;
    int sub_cached_buffer_set;
    WmwlBuffer *sub_cached_buffer;
    int sub_cached_offset_valid;
    int32_t sub_cached_offset_x, sub_cached_offset_y;
    int sub_cached_geometry_valid;
    int32_t sub_cached_geo_x, sub_cached_geo_y, sub_cached_geo_w, sub_cached_geo_h;
    int sub_cached_input_valid;
    int sub_cached_input_set;
    int sub_cached_input_count;
    WmwlRegionRect *sub_cached_input_rects;
    int sub_cached_opaque_valid;
    int sub_cached_opaque_set;
    int sub_cached_opaque_count;
    WmwlRegionRect *sub_cached_opaque_rects;
    int sub_cached_transform_valid;
    int32_t sub_cached_transform;
    int sub_cached_scale_valid;
    int32_t sub_cached_scale;
    int sub_cached_vp_reset, sub_cached_vp_src, sub_cached_vp_dst;
    int sub_cached_vp_psrc_valid, sub_cached_vp_pdst_valid;
    double sub_cached_vp_psrc_x, sub_cached_vp_psrc_y;
    double sub_cached_vp_psrc_w, sub_cached_vp_psrc_h;
    int32_t sub_cached_vp_pdst_w, sub_cached_vp_pdst_h;
    int sub_cached_alpha_pending;
    uint32_t sub_cached_alpha_value;
    int sub_cached_content_pending;
    uint32_t sub_cached_content_value;
    int sub_cached_fifo_set;
    uint64_t sub_cached_deadline;

    /* wl_surface.attach x/y or wl_surface.offset: pending for this commit,
     * attach_delta is the committed nonzero buffer delta (cursor hotspot
     * decrement, Anvil/Smithay semantics). */
    int attach_offset_pending;
    int32_t attach_offset_x, attach_offset_y;
    int attach_delta_valid;
    int32_t attach_delta_x, attach_delta_y;

    /* WM-drawn border */
    int32_t border_w;
    uint32_t border_argb;

    /* xwayland_shell_v1 association: the serial is double-buffered (applied
     * on commit) and matched against WL_SURFACE_SERIAL on an X11 window. */
    XwlSurfaceAssocState xwl_assoc;
    struct wl_resource *xwl_surface_res;

    /* protocol role objects owned by this surface */
    struct wl_resource *decoration_res;
    struct wl_resource *fractional_scale_res;

    /* explicit synchronization (linux-drm-syncobj-v1) */
    WmwlSyncState sync;
    int attach_pending;       /* a wl_surface.attach happened since commit */
    int attach_same;          /* ... and it re-used the buffer already current
                               * (no held_prev to restore if the commit is
                               * held by fifo/commit-timing) */

    /* pointer constraints: at most one lock and one confine per surface */
    struct wl_resource *lock_res;
    struct wl_resource *confine_res;
    int confine_count;
    WmwlRegionRect confine_rects[16];

    /* keyboard-shortcuts-inhibit: >0 while an inhibitor for this surface
     * exists. Input then bypasses the WM (keys go straight to the client). */
    int shortcuts_inhibited;

    /* wp_viewporter: source rect (surface coordinates) and destination size,
     * double-buffered (pending fields latched at commit). */
    struct wl_resource *viewport_res;
    int vp_src_set, vp_dst_set;
    int vp_pending_src, vp_pending_dst;
    int vp_pending_reset;     /* viewport destroyed: clear state on next commit */
    int vp_psrc_valid, vp_pdst_valid;
    double vp_src_x, vp_src_y, vp_src_w, vp_src_h;
    double vp_psrc_x, vp_psrc_y, vp_psrc_w, vp_psrc_h;
    int32_t vp_dst_w, vp_dst_h;
    int32_t vp_pdst_w, vp_pdst_h;

    /* wp_alpha_modifier_v1: multiplier in wl_fixed (0x10000 = opaque). */
    struct wl_resource *alpha_res;
    uint32_t alpha_modifier;
    uint32_t alpha_pending_value;
    int alpha_pending;

    /* wp_content_type_v1 */
    struct wl_resource *content_type_res;
    uint32_t content_type;
    uint32_t content_type_pending_value;
    int content_type_pending;

    /* wp_fifo_v1 and wp_commit_timing_v1 */
    struct wl_resource *fifo_res;
    int fifo_set_pending, fifo_wait_pending, fifo_barrier;
    struct wl_resource *commit_timer_res;
    /* The next request is independent of the already committed timer.
     * Zero is a valid request (an immediate deadline). */
    int timestamp_pending;
    uint64_t pending_deadline;
    uint32_t commit_waits;
    uint64_t commit_time_ns;
    int commit_timed;
    struct wl_event_source *commit_timer;

    /* Buffer held back by fifo/commit-timing until the constraint clears. */
    WmwlBuffer *pending_buffer;
    /* Previous buffer kept alive across attach->commit so a held commit can
     * restore the old content. */
    WmwlBuffer *held_prev;

    /* wp_presentation_feedback objects waiting for the next present.
     * commit_gen counts commits; a feedback created for commit N+1 is only
     * discarded once a newer commit arrives. */
    struct wl_list present_feedbacks;
    int commit_gen;

    /* wp_tearing_control_v1 */
    struct wl_resource *tearing_res;
    uint32_t tearing_hint;

    /* xdg-dialog hint and xdg-toplevel-drag offsets */
    int dialog_hint;
    /* xdg_dialog_v1 object created for this surface. It keeps the surface in
     * its user data and can outlive it, so surface_ext_free severs it (the
     * request handlers check for NULL). */
    struct wl_resource *dialog_res;
    int32_t drag_x_offset, drag_y_offset;
    /* Fixed content edges while an animated resize awaits client commit. */
    int32_t resize_right, resize_bottom, resize_frame_w, resize_frame_h;
    int resize_far_x, resize_far_y;
    /* Last frame size reported to the WM for this configure. */
    int32_t reported_w, reported_h;
};

typedef struct WmwlBar {
    uint32_t id;
    int32_t x, y, w, h; /* active geometry (w/h are 0 while unmapped) */
    int32_t want_w, want_h; /* configured size restored on map */
    int32_t buf_w, buf_h; /* allocated pixel buffer dimensions */
    int mapped;
    int dead;
    uint32_t *pixels; /* ARGB (0xAARRGGBB), opaque unless alpha-blended */
    GLuint tex;
    int tex_valid;
} WmwlBar;

typedef struct WmwlKbd {
    struct wl_resource *resource;
    struct wl_list link;
    WmwlSurface *focused;
} WmwlKbd;

typedef struct WmwlPtr {
    struct wl_resource *resource;
    WmwlHost *host;
    struct wl_list link;
    WmwlSurface *focused;
    double sx, sy;
    /* Latest wl_pointer.enter serial sent to this pointer resource; set_cursor
     * requests whose serial does not match it are ignored. */
    uint32_t enter_serial;
    int has_enter;
} WmwlPtr;

/* Blood backend/wayland/input/gestures.blood reads these prefixes directly; keep in sync. */
_Static_assert(offsetof(WmwlSurface, resource) == 0u, "gesture surface prefix");
_Static_assert(offsetof(WmwlPtr, focused) == 32u, "gesture pointer prefix");

/* One frame of pending wl_pointer axis input, batched between axis events and
 * wl_pointer.frame. Axes are indexed by wl_pointer_axis (0 vertical, 1
 * horizontal). Used for both the parent compositor's pointer and the wlr
 * virtual pointer, then delivered to focused inner wl_pointer resources with
 * per-resource version gating. */
typedef struct WmwlAxisBatch {
    int active;
    int has_source;
    uint32_t source;
    int has_axis[2];
    double amount[2];
    int has_v120[2];
    int32_t v120[2];
    int has_discrete[2];
    int32_t discrete[2];
    int has_relative[2];
    uint32_t relative[2];
    int has_stop[2];
    uint32_t stop_time[2];
    uint32_t time;
} WmwlAxisBatch;

typedef struct WmwlTouch {
    struct wl_resource *resource;
    struct wl_list link;
    uint32_t frame_pending;
} WmwlTouch;

/* One seat resource bound by an inner client: seat capability changes
 * (parent touch appearing/disappearing, DRM touch devices, tests) are pushed
 * to every bound seat object. */
typedef struct WmwlSeatRes {
    struct wl_resource *resource;
    WmwlHost *host;
    struct wl_list link;
} WmwlSeatRes;

/* ABI mirrors used by the Blood input host (generated field accessors and
 * explicit allocation sizes for the C-visible resource records). */
_Static_assert(sizeof(WmwlKbd) == 32u, "WmwlKbd layout");
_Static_assert(sizeof(WmwlPtr) == 64u, "WmwlPtr layout");
_Static_assert(sizeof(WmwlTouch) == 32u, "WmwlTouch layout");
_Static_assert(sizeof(WmwlSeatRes) == 32u, "WmwlSeatRes layout");

/* Active touch point tracked across down/motion/up/frame/cancel. The surface
 * id is captured at down and resolved on each event (focus lock for the
 * contact lifetime); surface ids are never reused, and a destroyed surface
 * cancels its points in touch_surface_gone(). In WM touch mode a contact waits
 * (pending) until Blood claims it for a WM gesture or releases it for normal
 * client delivery; wm_claimed is 1 (consumed) or 2 (captured, pointer-like
 * motion/release events follow). State layout is mirrored by
 * backend/wayland/touch/touch_delivery.blood; keep both sides in sync.
 */
#define WM_TOUCH_MAX_POINTS 16
#define WM_TOUCH_PENDING_CAP 64
typedef struct TouchPointState {
    int active;
    int32_t id;
    uint32_t surface_id;
    double x, y;             /* host global coordinates */
    int pointer_emulated;    /* client had no wl_touch: pointer fallback */
    uint32_t time;
    int pending;             /* waiting for Blood touch verdict */
    int wm_claimed;          /* 1 consumed, 2 captured (drag/gesture) */
    int delivered;           /* down reached the client (native/emulated) */
    int cancelled;           /* pending point cancelled before verdict */
    int ended;               /* pending point lifted before verdict */
    int motion_seen;
    double down_x, down_y;
    uint32_t down_time;
    uint32_t down_serial;
    uint32_t up_time;
    uint32_t win;            /* target window/bar id */
} TouchPointState;
typedef TouchPointState WmwlTouchPoint;

/* One pending WM touch decision passed to Blood through touch_pending_take. */
typedef struct TouchPendingEntry {
    int32_t slot;
    int32_t x, y;
    uint32_t win;
    uint32_t flags;
} TouchPendingEntry;
typedef TouchPendingEntry WmwlTouchPending;

/* Mirrors TouchDeliveryState in backend/wayland/touch/touch_delivery.blood. */
typedef struct TouchDeliveryState {
    uint32_t wm_mode;
    uint32_t pending_head;
    uint32_t pending_tail;
    uint32_t pad;
    TouchPointState points[WM_TOUCH_MAX_POINTS];
    TouchPendingEntry pending[WM_TOUCH_PENDING_CAP];
} TouchDeliveryState;

_Static_assert(sizeof(TouchPointState) == 96, "TouchPointState layout");
_Static_assert(offsetof(TouchPointState, x) == 16, "TouchPointState x offset");
_Static_assert(offsetof(TouchPointState, down_x) == 64, "TouchPointState down_x offset");
_Static_assert(offsetof(TouchPointState, win) == 92, "TouchPointState win offset");
_Static_assert(sizeof(TouchPendingEntry) == 20, "TouchPendingEntry layout");
_Static_assert(sizeof(TouchDeliveryState) == 2832, "TouchDeliveryState layout");
_Static_assert(offsetof(TouchDeliveryState, points) == 16, "TouchDeliveryState points offset");
_Static_assert(offsetof(TouchDeliveryState, pending) == 1552, "TouchDeliveryState pending offset");

#define WM_TOUCH_PENDING_OVER_BORDER 1u
#define WM_TOUCH_PENDING_AUTO_DELIVER 2u
#define WM_TOUCH_PENDING_OTHER_CLAIMED 4u
#define WM_TOUCH_PENDING_BAR 8u
#define WM_TOUCH_PENDING_LAYER 16u

/* Pseudo evdev codes used only between the host and Blood for WM-owned
 * contact/drag transport (never delivered as pointer buttons to clients).
 * Values stay below BTN_MOUSE so x11_button_of passes them through unchanged. */
#define WM_TOUCH_RELEASE_UP_CODE 251u
#define WM_TOUCH_RELEASE_CANCEL_CODE 252u
#define WM_XDG_DRAG_DROP_CODE 253u
#define WM_XDG_DRAG_CANCEL_CODE 254u

typedef struct WmwlOutputRes {
    uint32_t connector_index;
    struct wl_resource *resource;
    struct wl_list link;
} WmwlOutputRes;

/* ------------------------------------------------------------------------- */
/* XWayland                                                                  */
/* ------------------------------------------------------------------------- */
/*
 * XWayland is a client of this compositor: it creates one wl_surface per X11
 * window, backed by wl_shm buffers (no wl_drm/linux-dmabuf global is
 * advertised, so Xwayland falls back to shared memory). The WM plays the X11
 * window manager over a second xcb connection to the Xwayland server (the
 * socket passed as `-wm`). X11 windows are exposed to the WM as ordinary u32
 * window ids from the same counter as Wayland surfaces, so the
 * backend-neutral WM manages both kinds through the same Backend operations.
 *
 * Display reservation: an X11 display (:N, lock file plus listening sockets)
 * is reserved when the host opens, so DISPLAY can be exported to children
 * before any Xwayland process exists. The first connection to the reserved
 * sockets starts Xwayland (`-displayfd`, `-listenfd`, `-wm`); when the server
 * exits (idle termination included) the reservation survives and the next
 * connection starts a fresh instance.
 *
 * Known limitations (see the section implementation comments for details):
 * - zwp_xwayland_keyboard_grab_manager_v1 is not advertised: X11 grabs are
 *   only honoured inside the X server (anti-re-grab policy is the seat's
 *   normal "WM sees every key, client sees keys while focused" rule).
 * - Drag-and-drop between X11 and Wayland clients is not bridged; the
 *   clipboard bridge is text-only and eager (one MIME type, no INCR).
 * - XI2, tablet and touch input from Xwayland are not forwarded.
 * - The server runs with -ac (no X access control): an Xauthority cookie is
 *   TODO, so any local user can connect to the nested display.
 * - WM_TAKE_FOCUS is not sent; focus is set with XSetInputFocus directly.
 */

#define XWL_MAX_WINDOWS 512

/* Atoms interned on the XWM connection. */
enum {
    XWL_A_WM_PROTOCOLS, XWL_A_WM_DELETE_WINDOW, XWL_A_WM_STATE, XWL_A_WM_CHANGE_STATE,
    XWL_A_WM_TAKE_FOCUS, XWL_A_WM_NAME, XWL_A_NET_WM_NAME, XWL_A_UTF8_STRING,
    XWL_A_WM_CLASS, XWL_A_WM_TRANSIENT_FOR, XWL_A_WM_NORMAL_HINTS, XWL_A_WM_HINTS,
    XWL_A_NET_WM_WINDOW_TYPE, XWL_A_NET_WM_STATE, XWL_A_NET_WM_STATE_FULLSCREEN,
    XWL_A_NET_WM_STATE_MAXIMIZED_VERT, XWL_A_NET_WM_STATE_MAXIMIZED_HORZ,
    XWL_A_NET_WM_STATE_HIDDEN, XWL_A_NET_ACTIVE_WINDOW, XWL_A_NET_CLOSE_WINDOW,
    XWL_A_WL_SURFACE_ID, XWL_A_NET_WM_PID, XWL_A_NET_WM_DESKTOP,
    XWL_A_CLIPBOARD, XWL_A_TARGETS, XWL_A_TIMESTAMP, XWL_A_TEXT, XWL_A_INCR,
    XWL_A_INSTANTWM_SELECTION, XWL_A_WM_S0, XWL_A_WL_SURFACE_SERIAL,
    XWL_A_NET_SUPPORTED, XWL_A_NET_SUPPORTING_WM_CHECK,
    XWL_A_NET_NUMBER_OF_DESKTOPS, XWL_A_NET_CURRENT_DESKTOP,
    XWL_A_NET_DESKTOP_NAMES, XWL_A_NET_DESKTOP_VIEWPORT,
    XWL_A_NET_DESKTOP_GEOMETRY, XWL_A_NET_WORKAREA, XWL_A_NET_CLIENT_LIST,
    XWL_A_NET_CLIENT_INFO, XWL_A_NET_WM_STATE_MODAL,
    XWL_A_NET_SYSTEM_TRAY_S0, XWL_A_NET_SYSTEM_TRAY_OPCODE,
    XWL_A_NET_SYSTEM_TRAY_ORIENTATION, XWL_A_NET_WM_WINDOW_TYPE_DIALOG,
    XWL_A_NET_STARTUP_ID,
    XWL_A_NET_WM_MOVERESIZE,
    XWL_A_XDND_AWARE,
    XWL_A_XDND_ENTER,
    XWL_A_XDND_LEAVE,
    XWL_A_XDND_POSITION,
    XWL_A_XDND_STATUS,
    XWL_A_XDND_DROP,
    XWL_A_XDND_FINISHED,
    XWL_A_XDND_SELECTION,
    XWL_A_XDND_ACTION_COPY,
    XWL_A_XDND_TYPE_LIST,
    XWL_A_XDND_ACTION_LIST,
    XWL_A_XDND_ACTION_MOVE,
    XWL_A_COUNT
};

/* WM_STATE values (ICCCM 4.1.3.1). */
#define XWL_WM_STATE_EV_MAP 1u
#define XWL_WM_STATE_EV_HIDE 2u
#define XWL_WM_STATE_EV_ICONIFY 3u
#define XWL_WM_STATE_EV_UNMAP 4u
#define XWL_WM_STATE_EV_DESTROY 5u

#define XWL_WM_STATE_WITHDRAWN 0u
#define XWL_WM_STATE_NORMAL 1u
#define XWL_WM_STATE_ICONIC 3u

#define XWL_EWMH_DESKTOPS_MAX 256
#define XWL_EWMH_NAMES_MAX 8192
#define XWL_EWMH_CLIENTS_MAX 512

/* One client record of the EWMH snapshot (matches backend/x11/xwayland.blood). */
typedef struct WmwlEwmhClient {
    uint32_t win;
    uint32_t tags;
    uint32_t monitor_num;
    uint32_t desktop;
} WmwlEwmhClient;

/* Action masks and policy records shared with backend/x11/xwayland_xwm.blood. */
#define XWL_WIN_ACT_NONE 0u
#define XWL_WIN_ACT_SELECT_EVENTS (1u << 0)
#define XWL_WIN_ACT_REFRESH_GEOMETRY (1u << 1)
#define XWL_WIN_ACT_REFRESH_PROPS (1u << 2)
#define XWL_WIN_ACT_ASSOCIATE (1u << 3)
#define XWL_WIN_ACT_CONFIGURE_X (1u << 4)
#define XWL_WIN_ACT_WM_STATE_WRITE (1u << 5)
#define XWL_WIN_ACT_MAP_X (1u << 6)
#define XWL_WIN_ACT_UNMAP_X (1u << 7)
#define XWL_WIN_ACT_SURFACE_SHOW (1u << 8)
#define XWL_WIN_ACT_SURFACE_PLACE (1u << 9)
#define XWL_WIN_ACT_SURFACE_HIDE (1u << 10)
#define XWL_WIN_ACT_OVERLAY_FOCUS (1u << 11)
#define XWL_WIN_ACT_FOCUS (1u << 12)
#define XWL_WIN_ACT_PUSH_EXPOSE (1u << 13)
#define XWL_WIN_ACT_PUSH_MAP_REQUEST (1u << 14)
#define XWL_WIN_ACT_PUSH_UNMAP_NOTIFY (1u << 15)
#define XWL_WIN_ACT_PUSH_DESTROY_NOTIFY (1u << 16)
#define XWL_WIN_ACT_PUSH_CONFIGURE_REQUEST (1u << 17)
#define XWL_WIN_ACT_REMOVE (1u << 18)
#define XWL_WIN_ACT_FLUSH (1u << 19)
#define XWL_WIN_ACT_GRANT_CONFIGURE (1u << 20)
#define XWL_WIN_ACT_CLEAR_SURFACE_ID (1u << 21)

#define XWL_ASSOC_ACT_NONE 0u
#define XWL_ASSOC_ACT_BIND (1u << 0)
#define XWL_ASSOC_ACT_SET_SURFACE_ID (1u << 1)
#define XWL_ASSOC_ACT_SHOW (1u << 2)
#define XWL_ASSOC_ACT_PLACE (1u << 3)
#define XWL_ASSOC_ACT_OVERLAY_FOCUS (1u << 4)

#define XWL_SURF_SERIAL_ACT_NONE 0u
#define XWL_SURF_SERIAL_ACT_COMMIT (1u << 0)
#define XWL_SERIAL_ACT_NONE 0u
#define XWL_SERIAL_ACT_LOOKUP_SURFACE (1u << 0)

#define XWL_OVERLAY_ACT_NONE 0u
#define XWL_OVERLAY_ACT_SET_KBD (1u << 0)
#define XWL_OVERLAY_ACT_X_FOCUS (1u << 1)
#define XWL_OVERLAY_ACT_KBD_UPDATE (1u << 2)
#define XWL_OVERLAY_ACT_CLEAR_KBD (1u << 3)
#define XWL_OVERLAY_ACT_X_FOCUS_NONE (1u << 4)
#define XWL_OVERLAY_ACT_RESTORE_X_FOCUS (1u << 5)

#define XWL_FOCUS_ACT_NONE 0u
#define XWL_FOCUS_ACT_CLEAR_OVERLAY (1u << 0)
#define XWL_FOCUS_ACT_FOCUS_SURFACE (1u << 1)
#define XWL_FOCUS_ACT_SET_X_FOCUS (1u << 2)
#define XWL_FOCUS_ACT_TAKE_FOCUS (1u << 3)
#define XWL_FOCUS_ACT_ACTIVE_PROP (1u << 4)
#define XWL_FOCUS_IN_ACT_NONE 0u
#define XWL_FOCUS_IN_ACT_PUSH (1u << 0)

#define XWL_PROP_ACT_NONE 0u
#define XWL_PROP_ACT_ASSOCIATE 1u
#define XWL_PROP_ACT_READ_WM_STATE 2u
#define XWL_PROP_ACT_REFRESH 3u

#define XWL_CLIP_ACT_NONE 0u
#define XWL_CLIP_ACT_READ_X11 (1u << 0)
#define XWL_CLIP_ACT_CLEAR_X11_OWNER (1u << 1)
#define XWL_CLIP_ACT_SET_X11_OWNER_SELF (1u << 2)
#define XWL_CLIP_ACT_CHECK_X11 (1u << 3)
#define XWL_CLIP_ACT_PUSH_WAYLAND (1u << 4)

/* Keep in sync with XwlWindowPolicy in backend/x11/xwayland_xwm.blood. */
typedef struct XwlWindowPolicy {
    uint64_t serial;          /* WL_SURFACE_SERIAL client message */
    uint32_t managed;         /* delivered to the WM as a client */
    uint32_t mapped;          /* the WM mapped it (X MapWindow sent) */
    uint32_t map_requested;   /* a map event was already delivered */
    uint32_t override_redirect;
    uint32_t presentation_hidden; /* off-tag presentation hide; X window stays mapped */
    uint32_t ignore_unmap;    /* our own XUnmapWindow generated an UnmapNotify */
    uint32_t wm_state;
    uint32_t associated;      /* surface pointer is non-NULL */
    uint32_t serial_valid;
    uint32_t state_fullscreen;
    uint32_t state_max_v;
    uint32_t state_max_h;
    uint32_t has_desktop_hint;
    uint32_t desktop_hint;
} XwlWindowPolicy;

/* Keep in sync with XwlClipboardState in backend/x11/xwayland_xwm.blood. */
typedef struct XwlClipboardState {
    uint32_t owner;           /* XWL_SEL_OWNER_*: Blood selection_step state */
    uint32_t sel_owned;
    uint32_t check_x11;
    uint32_t push_wayland;
    uint32_t last_owner;
    uint32_t pad;
} XwlClipboardState;

/* Keep in sync with XwlDisplayFdState in backend/x11/xwayland_xwm.blood. */
typedef struct XwlDisplayFdState {
    uint8_t buf[32];
    uint32_t len;
    uint32_t pad;
} XwlDisplayFdState;

/* Keep in sync with XwlSizeHints in backend/x11/xwayland_xwm.blood. */
typedef struct XwlSizeHints {
    int32_t min_w;
    int32_t min_h;
    int32_t max_w;
    int32_t max_h;
} XwlSizeHints;

/* One X11 window tracked by the XWM. backend/common/window_host.blood mirrors this
 * layout as XwlWindowMirror and reads/writes the policy and launch fields. */
typedef struct XwlWindow {
    uint32_t id;              /* WM-visible id (shared counter with surfaces) */
    xcb_window_t xid;
    WmwlSurface *surface;     /* associated Xwayland wl_surface, may be NULL */
    int32_t x, y, w, h;
    XwlWindowPolicy policy;
    uint32_t parent_xid;
    int32_t min_w, min_h, max_w, max_h;
    uint32_t pid;
    char title[256];
    char app_id[128];
    char startup_id[128];
    int32_t base_width, base_height, width_inc, height_inc;
} XwlWindow;

_Static_assert(sizeof(XwlWindow) == 648, "XwlWindow mirror layout");
_Static_assert(offsetof(XwlWindow, surface) == 8, "XwlWindow surface offset");
_Static_assert(offsetof(XwlWindow, policy) == 32, "XwlWindow policy offset");
_Static_assert(offsetof(XwlWindow, policy.presentation_hidden) == 56,
               "XwlWindow policy presentation_hidden offset");
_Static_assert(offsetof(XwlWindow, pid) == 116, "XwlWindow pid offset");
_Static_assert(offsetof(XwlWindow, startup_id) == 504,
               "XwlWindow startup_id offset");
_Static_assert(sizeof(WmwlBar) == 64, "WmwlBar array element stride");

/* XWayland host state, owned by WmwlHost. */
typedef struct Xwl {
    int inited;
    int available;            /* a display reservation exists */
    int display_number;       /* :N, -1 when none */
    char lock_path[64];
    int lock_fd;
    int listen_fd[2];
    int listen_count;
    struct wl_event_source *listen_src[2];
    int started;              /* an Xwayland process was spawned */
    int ready;                /* the XWM connection is up */
    pid_t pid;
    int wm_fd;
    int displayfd[2];
    /* -displayfd line accumulator: Xwayland writes the number and the
     * trailing newline in two separate writes, so a single read can split
     * the line. See xwl_displayfd_cb(). */
    XwlDisplayFdState displayfd_line;
    struct wl_event_source *displayfd_src;
    struct wl_event_source *wm_src;
    struct wl_event_source *xcb_src;
    struct wl_event_source *sel_timer;
    xcb_connection_t *conn;
    xcb_window_t root;
    xcb_atom_t atoms[XWL_A_COUNT];
    xcb_window_t wm_check_window; /* EWMH _NET_SUPPORTING_WM_CHECK window */
    /* Last EWMH snapshot pushed from the WM model (applied whenever the XWM
     * connection comes up or restarts). */
    int ewmh_valid;
    uint32_t ewmh_desktop_count;
    uint32_t ewmh_current_desktop;
    uint32_t ewmh_desktop_w;
    uint32_t ewmh_desktop_h;
    uint32_t ewmh_active_window; /* WM-visible window id */
    size_t ewmh_names_len;
    uint8_t ewmh_names[XWL_EWMH_NAMES_MAX];
    size_t ewmh_workarea_count;
    uint32_t ewmh_workareas[XWL_EWMH_DESKTOPS_MAX * 4];
    size_t ewmh_client_count;
    WmwlEwmhClient ewmh_clients[XWL_EWMH_CLIENTS_MAX];
    xcb_window_t sel_window;  /* proxy clipboard owner/requestor */
    xcb_atom_t sel_prop;
    /* Clipboard bridge policy state; bytes stay C. */
    XwlClipboardState clip;
    int sel_syncing;
    char *sel_mime;
    WmwlDataSource *dnd_source;
    uint32_t dnd_target;
    uint32_t dnd_accepted;
    uint32_t dnd_dropped;
    uint32_t dnd_wait_status;
    uint32_t dnd_probing;
    uint32_t dnd_actions;
    uint32_t dnd_position, dnd_time, dnd_motion_pending;
    uint64_t dnd_generation;
    uint64_t dnd_release; /* pending drop, original uint32_t timestamp plus one */
    void *selection_streams;
    uint32_t primary_owner;
    int primary_pending;
    char *primary_mime;
    uint8_t *primary_data;
    size_t primary_len;
    uint8_t *sel_data;
    size_t sel_len;
    int32_t focused_xid;
    int ignore_focus;
    int failures;
    XwlWindow wins[XWL_MAX_WINDOWS];
    int win_count;
} Xwl;

_Static_assert(offsetof(Xwl, ready) == 116, "Xwl prefix ready offset");
_Static_assert(offsetof(Xwl, clip) == 21000, "Xwl clipboard offset");

/* One committed xdg-activation token (bounded ring). Externally minted
 * tokens (XDG_ACTIVATION_TOKEN for spawned children) also carry the launch
 * startup id so an activation can tag the target surface for adoption. */
#define WM_ACTIVATION_TOKENS 64
#define WM_ACTIVATION_TOKEN_TTL_MS 5000u
typedef struct WmwlActivationToken {
    char token[48];
    uint32_t surface_id;
    int valid;
    uint64_t expires_ms;       /* monotonic ms; 0 = stamped on first prune */
    uint8_t startup_id[128];
    uint32_t has_launch;
} WmwlActivationToken;

/* One lazily loaded fallback face covering a single codepoint. */
typedef struct WmwlFallbackFace {
    FT_Face face;
    uint32_t cp;
} WmwlFallbackFace;

typedef struct WmwlPendingKey {
    uint32_t code, target;
    int pressed;
    uint32_t time; /* source input event timestamp (monotonic ms) */
    uint64_t serial; /* distinguish re-press before the first verdict */
    /* Modifier state captured after xkb_state_update_key for this event. It
     * is restored to the focused keyboard before the key is forwarded so
     * batched/queued modifier changes cannot overtake deferred key events. */
    uint32_t mods_depressed, mods_latched, mods_locked, mods_group;
} WmwlPendingKey;
_Static_assert(sizeof(WmwlPendingKey) == 40u, "WmwlPendingKey layout");
_Static_assert(sizeof(WmwlFallbackFace) == 16u, "WmwlFallbackFace array element stride");

/* Bounded history of recent user-interaction input serials delivered to a
 * client (pointer button press, key press, touch down). Mirrored by
 * WmwlInputSerial/WmwlInputSerialHistory in
 * backend/wayland/input/input_serial_history.blood; xdg_popup.grab validates against
 * it and xdg_toplevel.move/resize consumes an entry. */
#define WM_INPUT_SERIAL_HISTORY_CAP 16
enum {
    WM_INPUT_SERIAL_KIND_NONE = 0,
    WM_INPUT_SERIAL_KIND_POINTER = 1,
    WM_INPUT_SERIAL_KIND_KEY = 2,
    WM_INPUT_SERIAL_KIND_TOUCH = 3,
};
typedef struct WmwlInputSerial {
    uint32_t serial;
    uint32_t kind;
    uint64_t client; /* wl_client pointer identity */
} WmwlInputSerial;
_Static_assert(sizeof(WmwlInputSerial) == 16u, "WmwlInputSerial layout");
typedef struct WmwlInputSerialHistory {
    WmwlInputSerial entries[WM_INPUT_SERIAL_HISTORY_CAP];
    uint32_t count;
    uint32_t pad;
} WmwlInputSerialHistory;
_Static_assert(sizeof(WmwlInputSerialHistory) ==
               WM_INPUT_SERIAL_HISTORY_CAP * sizeof(WmwlInputSerial) + 8u,
               "WmwlInputSerialHistory layout");

struct WmwlHost {
    int open;
    int nested;

    /* our display (server) */
    struct wl_display *display;
    struct wl_event_loop *loop;
    char socket[108];

    struct wl_global *compositor_global;
    struct wl_global *subcompositor_global;
    struct wl_global *shm_global;
    struct wl_global *seat_global;
    struct wl_global *output_global;
    void *connector_slots; /* backend/wayland/core/core_host.blood ConnectorSlot array */
    uint32_t connector_count;
    struct wl_global *xdg_wm_base_global;
    struct wl_global *layer_shell_global;
    struct wl_global *data_device_manager_global;
    struct wl_global *primary_selection_global;
    struct wl_global *idle_inhibit_global;
    struct wl_global *idle_notify_global;
    struct wl_global *session_lock_global;
    struct wl_global *screencopy_global;
    struct wl_global *xwayland_shell_global;
    struct wl_global *decoration_global;
    struct wl_global *activation_global;
    struct wl_global *cursor_shape_global;
    struct wl_global *fractional_scale_global;
    struct wl_global *text_input_global;
    struct wl_global *toplevel_icon_global;
    struct wl_global *dmabuf_global;
    struct wl_global *syncobj_global;
    struct wl_global *wl_drm_global;
    char wl_drm_device[128];

    /* linux-dmabuf: formats/modifiers the GL stack can import (probed once;
     * empty when EGL has no dma-buf import, then only shm is advertised). */
    int dmabuf_probed;
    int dmabuf_import_ok;
    int dmabuf_modifiers_ok;
    int dmabuf_format_count;
    uint32_t dmabuf_formats[32];
    int dmabuf_mod_counts[32];
    uint64_t dmabuf_mods[32][16];
    dev_t dmabuf_main_device;
    /* Optional KMS scanout device for a scanout feedback tranche; stays 0 in
     * nested/headless (no direct scanout), hardware DRM wiring TODO(hw). */
    dev_t dmabuf_scanout_device;
    int drm_fd;               /* render node for syncobj waits, -1 when none */
    char drm_node_path[128];  /* path backing drm_fd (empty when none) */

    /* xdg-activation tokens: committed tokens with their target surface.
     * activation_valid_mask mirrors valid bits as last seen by push_event so
     * an activation can be matched to the token it consumed. */
    WmwlActivationToken activation_tokens[WM_ACTIVATION_TOKENS];
    uint64_t activation_valid_mask;
    uint32_t activation_next;
    uint64_t activation_counter;

    struct wl_list surfaces;
    struct wl_list stack;       /* toplevels, head = topmost */
    struct wl_list popups;
    struct wl_list layers[4];
    struct wl_list buffers;
    struct wl_list keyboard_resources;
    struct wl_list pointer_resources;
    struct wl_list output_resources;
    struct wl_list touch_resources;
    struct wl_list seat_resources;
    struct wl_list relative_pointers;

    /* clipboard / primary selection / drag-and-drop */
    struct wl_list data_sources;
    struct wl_list data_devices;
    struct wl_list primary_sources;
    struct wl_list primary_devices;
    struct wl_list offers;
    WmwlDataSource *selection_source;
    WmwlDataSource *primary_source;
    WmwlDataSource *drag_source;
    WmwlSurface *drag_focus;
    int drag_active;
    /* Blood WM handshake for xdg-toplevel-drag managed windows. */
    int toplevel_drag_wm_enabled;
    char *wm_clip_mime;
    uint8_t *wm_clip_data;
    size_t wm_clip_len;
    int wm_clip_primary;
    int wm_clip_owned;

    /* idle inhibit / idle notify */
    struct wl_list idle_inhibitors;
    struct wl_list idle_notifications;
    uint64_t idle_last_activity;
    int idle_inhibited;

    /* session lock */
    WmwlSessionLock *session_lock;

    /* popup grab (keyboard/pointer redirection until dismissed) */
    WmwlSurface *popup_grab;
    struct wl_resource *popup_grab_seat;

    /* advertised output scale and the parent output it came from.
     * `scale` is the integer wl_output scale (ceil of fractional).
     * `scale_milli` is the fractional source of truth (1000 = 1.0). */
    int32_t scale;
    int32_t scale_milli;
    struct wl_list host_outputs; /* parent outputs, owned by backend/wayland/hostwin/hostwin_host.blood */

    /* wlr-screencopy frames */
    struct wl_list copy_frames;

    int32_t width, height;

    WmwlSurface *focused;
    WmwlSurface *lock_focus;   /* keyboard/pointer target while locked */
    /* Layer-shell menu owning the keyboard (surface id, 0 when none). An id
     * rather than a pointer: the surface may be destroyed between two loop
     * ticks and xs->id is never reused. Resolved through input_keyboard_target. */
    uint32_t layer_kbd_id;
    /* Override-redirect X11 menu owning the keyboard (surface id, 0 none). */
    uint32_t xwl_kbd_id;

    double pointer_x, pointer_y;
    uint32_t hover_win;
    uint32_t last_pointer_serial;
    WmwlSurface *implicit_grab;
    uint32_t grab_buttons[32];
    uint32_t grab_serials[32];
    uint32_t drag_button;
    uint32_t last_key_serial;
    WmwlInputSerialHistory input_serial_history;
    /* WM-claimed border-ring buttons: matching releases stay withheld from
     * the focused client even after a drag moves the pointer into content. */
    uint32_t wm_claimed_buttons[8];
    uint32_t wm_claimed_button_count;

    WmwlEvent *events;
    uint32_t event_capacity;
    uint32_t ev_head, ev_tail;
    uint32_t dropped_events;

    /* Deferred key forwarding policy: when Blood's backend wrapper enables
     * it, each WM key event stays pending until wmwl_key_result reports
     * whether the WM consumed it. Consumed presses are not sent to the
     * focused client; unbound keys (and their release) are forwarded. */
    int key_policy;
    WmwlPendingKey *pending_keys;
    uint32_t pk_head, pk_tail;
    uint8_t key_state[WM_KEY_STATE_CAP];
    uint32_t key_target[WM_KEY_STATE_CAP];

    /* Deferred pointer-button forwarding policy: when Blood's backend wrapper
     * enables it, a client press that the WM also sees stays pending until
     * wmwl_pointer_button_result reports whether the WM consumed it. Consumed
     * presses are withheld and their release is claimed away; unbound content
     * presses are forwarded to the focused client. */
    int pointer_policy;
    uint32_t pending_pointer_button;
    /* Physical pointer buttons currently held (shared PointerButtons layout,
     * updated at host input edges including touch pointer emulation). */
    uint32_t pointer_button_mask;

    uint32_t next_win;
    uint32_t next_bar;

    WmwlBar bars[WM_MAX_BARS];
    int bar_count;
    WmwlBar *draw_bar;
    int32_t draw_w, draw_h;

    /* xkb: xkb_keymap/xkb_state/keymap_str and mods_* are the active keyboard
     * view sent to clients and used for WM translation. They borrow either
     * the physical keyboard state below or the active virtual-keyboard
     * device record (active_keyboard_device != 0). */
    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;
    char *keymap_str;
    size_t keymap_size;
    /* Set once an explicit configured layout was applied; later parent
     * wl_keyboard.keymap updates must not clobber it. */
    int xkb_layout_configured;
    uint32_t mods_depressed, mods_latched, mods_locked, mods_group;
    /* Physical keyboard device state, owned independently of virtual
     * keyboards so temporary zwp_virtual_keyboard_v1 keymaps never destroy
     * the physical layout. */
    struct xkb_keymap *physical_xkb_keymap;
    struct xkb_state *physical_xkb_state;
    char *physical_keymap_str;
    size_t physical_keymap_size;
    uint32_t physical_mods_depressed, physical_mods_latched,
             physical_mods_locked, physical_mods_group;
    /* Opaque virtual-keyboard device token currently owning the active view,
     * or 0 while the physical keyboard is active. */
    uint64_t active_keyboard_device;
    /* Last modifier state delivered to the focused keyboard clients. Kept
     * separate from the physical xkb state so deferred key verdicts can
     * restore each forwarded key's modifier snapshot in event order. */
    uint32_t sent_mods_depressed, sent_mods_latched, sent_mods_locked, sent_mods_group;
    int sent_mods_valid;

    /* parent (host window) side */
    struct wl_display *host_display;
    struct wl_event_source *host_source;
    struct wl_registry *host_registry;
    struct wl_compositor *host_compositor;
    struct xdg_wm_base *host_xdg_wm_base;
    struct wl_shm *host_shm;
    struct wl_seat *host_seat;
    struct wl_keyboard *host_keyboard;
    struct wl_pointer *host_pointer;
    struct wl_touch *host_touch;
    uint32_t host_seat_caps;
    /* Touch capability on our own seat: set from the parent wl_seat (nested),
     * from libinput touch devices (DRM) or by the native test hook. */
    int touch_available;
    TouchDeliveryState touch; /* Blood-owned touch delivery policy state */
    struct wl_surface *host_surface;
    struct xdg_surface *host_xdg_surface;
    struct xdg_toplevel *host_toplevel;
    struct wl_egl_window *host_egl_window;
    int host_configured;
    int host_closed;
    uint32_t host_pointer_enter_serial;
    /* Parent-pointer axis forwarding and virtual-pointer axis batching. */
    WmwlAxisBatch host_axis;
    WmwlAxisBatch vptr_axis;
    double scroll_factor;
    struct wl_surface *host_cursor_surface;
    struct wl_buffer *host_cursor_buffer;
    int32_t repeat_rate, repeat_delay;
    struct wl_event_source *shortcut_timer; /* DRM only */
    WmwlEvent shortcut;

    EGLDisplay egl_display;
    EGLContext egl_context;
    EGLSurface egl_surface;
    EGLConfig egl_config;

    GLuint program;
    GLuint attr_pos, attr_uv;
    GLint uni_size, uni_color, uni_tex, uni_mode, uni_lut, uni_gamma;
    GLuint vbo;
    int gl_ready;
    /* wlr-gamma-control LUT applied by the GLES2 scene shader. */
    int gamma_draw_enabled;
    GLuint gamma_lut_tex;
    int gamma_lut_ready;
    uint32_t gamma_lut_gen;

    /* text rendering */
    FT_Library ft;
    FT_Face ft_text;
    FT_Face ft_icon;
    FcPattern *ft_text_pattern; /* matched pattern, anchor for fallback */
    FcPattern *ft_icon_pattern;
    /* Per-codepoint fallback faces (fontconfig charset match), bounded. */
    WmwlFallbackFace fallbacks[WM_FALLBACK_FACES];
    int fallback_count;
    uint32_t nomatch_cps[WM_NOMATCH_CPS];
    int nomatch_count;

    /* XWayland display reservation, XWM connection and window table. */
    Xwl xwl;

    /* xdg-output objects (refresh when the output size changes) */
    struct wl_list xdg_outputs;
    /* xdg-foreign handles exported by clients: handle string -> surface id */
    struct wl_list foreign_exports;
    /* xdg-foreign imported objects, linked to their live export handle. */
    struct wl_list foreign_imports;
    uint32_t present_seq;
    /* foreign-toplevel managers and their per-toplevel handles */
    struct wl_list foreign_managers;
    struct wl_list foreign_handles;
    /* wlr-output-management heads, serial, and the power/enabled state */
    struct wl_list output_heads;
    uint32_t output_serial;
    int output_enabled;
    int output_power_off;
    /* Logical output config applied from [monitors] (nested single head). */
    int32_t output_x, output_y;
    int32_t output_transform;   /* wl_output_transform */
    uint32_t output_refresh;    /* millihertz */
    /* Active DRM connector identity for wl_output/xdg-output/head events;
     * zero while a nested/headless host uses the synthetic WL-1 output. */
    int drm_output_active;
    char drm_output_name[32];
    /* A client asked for tearing (async presentation): skip frame pacing. */
    int tearing_async;

    int dirty;
    /* Scene damage for the next presented frame, in root logical coordinates.
     * frame_damage_full forces a full redraw; otherwise frame_damage_rects
     * lists the changed regions. Empty with full==0 means frame scheduling
     * only (no scene pixels changed). */
    uint64_t scene_revision; /* survives presentation and copy damage consumption */
    int frame_damage_full;
    int frame_damage_count;
    WmwlRect frame_damage_rects[32];
    /* Accumulated screencopy damage since the last copied frame, in root
     * logical scene coordinates. Kept separate from frame_damage so present
     * completion never discards damage a waiting copy_with_damage frame needs.
     * copy_damage_have_frame is 0 before the first copied frame (whose damage
     * covers the whole requested frame). */
    int copy_damage_full;
    int copy_damage_count;
    int copy_damage_have_frame;
    int copy_damage_pad;
    WmwlRect copy_damage_rects[32];
    /* Set while a surface with an unsignalled explicit-sync acquire point was
     * skipped: the frame is re-queued instead of cleared. */
    int sync_blocked;
    /* Host presentation pacing: one frame in flight at a time, driven by the
     * parent compositor's frame callback. */
    int host_frame_pending;
    uint64_t host_frame_requested_ns;
    uint64_t last_present_ns;
    uint32_t app_cursor_shape, app_cursor_kind;
    int wm_cursor_active;
    uint32_t cursor_shape;      /* built-in fallback set index (0..5) */
    uint32_t cursor_kind;       /* WCUR_*: semantic shape for theme lookup */
    struct wl_cursor_theme *cursor_theme;
    int cursor_theme_tried;
    char cursor_theme_name[64];
    int32_t cursor_theme_size;
    /* Original process environment cursor settings captured on first apply, so
     * config edits do not get stuck behind values we wrote ourselves. */
    int cursor_env_captured;
    char cursor_env_theme[64];
    int32_t cursor_env_size;
    int cursor_buffer_owned;    /* buffer came from the theme: never destroy */
    /* Current cursor image exported for image-copy capture (theme pixels when
     * the xcursor file is readable, built-in fallback otherwise). RGBA8 rows
     * top-down; colors are multiplied by alpha like wl_cursor shm buffers. */
    uint8_t *cursor_img_rgba;
    GLuint cursor_texture;
    int cursor_texture_valid;
    int32_t cursor_img_w, cursor_img_h;
    int32_t cursor_img_hot_x, cursor_img_hot_y;
    int cursor_img_valid;
    int cursor_img_from_theme;
    uint32_t cursor_img_kind;
    uint32_t cursor_img_shape;
    int32_t cursor_img_size;
    char cursor_img_theme[64];
    /* wl_pointer.set_cursor (main seat):
     * mode 0 = no client cursor (compositor shape cursor), 1 = client surface,
     * 2 = hidden (set_cursor with a NULL surface). The client cursor is only
     * presented while the owning client's pointer focus is on one of its
     * surfaces; otherwise the compositor shape cursor shows. */
    int client_cursor_mode;
    WmwlSurface *client_cursor_surface;
    int32_t client_cursor_hot_x, client_cursor_hot_y;
    struct wl_client *client_cursor_client;
    struct wl_listener client_cursor_destroy_listener;
    int client_cursor_listener_added;
    int client_cursor_commit_gen;
    /* Parent wl_pointer cursor currently hidden because a client cursor (or
     * client hide request) is active. */
    int host_cursor_hidden;
    /* Cursor suppressed after native touch input until pointer motion resumes. */
    int touch_cursor_hidden;
    /* Test counter: a leave that would have marshalled a NULL surface was
     * suppressed (see wmwl_test_leave_once). */
    int32_t leave_null_attempts;
    /* Inactive decoded cursor images, owned by hostwin_cursor.blood. */
    void *cursor_history;
};

#define NESTED_DEBUG(...) do { \
    if (nested_debug_enabled()) fprintf(stderr, "instantwm[nested]: " __VA_ARGS__); \
} while (0)

/* Where a data source / offer / device came from: the plain clipboard,
 * primary selection, or one of the privileged data-control protocols. */
enum {
    WM_DATA_WL = 0,
    WM_DATA_PRIMARY,
    WM_DATA_EXT_CONTROL,
    WM_DATA_WLR_CONTROL,
};

/* Selection / clipboard / DnD model wire codes (backend/common/selection.blood). */
enum {
    XWL_SEL_OWNER_NONE = 0,
    XWL_SEL_OWNER_X11 = 1,
    XWL_SEL_OWNER_WAYLAND = 2,
};
enum {
    XWL_SEL_EV_X11_CHANGED = 0,
    XWL_SEL_EV_X11_CLEARED = 1,
    XWL_SEL_EV_WAYLAND_CHANGED = 2,
    XWL_SEL_EV_WAYLAND_CLEARED = 3,
};
enum {
    XWL_SEL_ACT_NOTHING = 0,
    XWL_SEL_ACT_READ_X11 = 1,
    XWL_SEL_ACT_SERVE_X11 = 2,
    XWL_SEL_ACT_CLEAR_BOTH = 3,
    XWL_SEL_ACT_IGNORE_ECHO = 4,
};
enum {
    WLSEL_OWNER_NONE = 0,
    WLSEL_OWNER_CLIENT = 1,
    WLSEL_OWNER_WM = 2,
};
enum {
    WLSEL_EV_CLIENT_SET = 0,
    WLSEL_EV_CLIENT_SET_SAME = 1,
    WLSEL_EV_CLIENT_CLEAR = 2,
    WLSEL_EV_WM_SET = 3,
    WLSEL_EV_SOURCE_GONE = 4,
};
enum {
    WLSEL_ACT_NONE = 0,
    WLSEL_ACT_CLEAR_WM = 1,
    WLSEL_ACT_CANCEL_OLD = 2,
    WLSEL_ACT_BROADCAST = 4,
    WLSEL_ACT_PUSH_XWL = 8,
};
enum {
    DND_ACT_NONE = 0,
    DND_ACT_MOTION = 1,
    DND_ACT_LEAVE = 2,
    DND_ACT_ENTER = 4,
};
enum {
    DND_DROP_SEND_DROP = 1,
    DND_DROP_PERFORMED = 2,
    DND_DROP_FINISHED = 4,
    DND_DROP_CANCELLED = 8,
    DND_DROP_LEAVE = 16,
};

struct WmwlDataSource {
    struct wl_resource *resource;
    struct wl_list link;
    char **mimes;
    int mime_count, mime_cap;
    uint32_t actions;
    int primary;
    int kind;      /* WM_DATA_* */
    int alive;
    /* Reserved by xdg_toplevel_drag_manager_v1.get_xdg_toplevel_drag: the
     * source cannot be used for set_selection or a second toplevel drag. */
    int drag_reserved;
};

/* ------------------------------------------------------------------------- */
/* Shared globals                                                            */
/* ------------------------------------------------------------------------- */

/* ------------------------------------------------------------------------- */
/* Cross-module prototypes                                                   */
/* ------------------------------------------------------------------------- */

/* --- backend/wayland/core/core_host.blood: host state, display/socket setup, event loop, lifecycle, output bind --- */
uint64_t host_handle(void);
void child_env_apply(WmwlHost *h);
WmwlHost *host_of(uint64_t handle);
double output_scale_of(const WmwlHost *h);
uint32_t now_ms(void);
uint64_t now_ns(void);
void mark_dirty(WmwlHost *h);
int nested_debug_enabled(void);
int reserve_event(WmwlHost *h, int key);
void push_event(WmwlHost *h, WmwlEvent ev);
void wmwl_push_event_activation(WmwlHost *h, WmwlEvent ev);
int pop_event(WmwlHost *h, WmwlEvent *out);
WmwlEvent event_new(uint32_t kind, uint32_t win);
WmwlSurface *surface_by_id(WmwlHost *h, uint32_t id);
WmwlBar *bar_by_id(WmwlHost *h, uint32_t id);
struct wl_client *surface_client(WmwlSurface *s);
WmwlSurface *surface_at(WmwlHost *h, int32_t x, int32_t y);
/* Drag-and-drop target hit test: skips the toplevel attached to the active
 * xdg_toplevel_drag_v1 (it must not participate in drag target selection). */
WmwlSurface *drag_target_surface_at(WmwlHost *h, int32_t x, int32_t y);
uint32_t window_at(WmwlHost *h, int32_t x, int32_t y);
uint32_t wmwl_scene_snapshot(uint64_t handle, WmwlSceneItem *out, size_t out_len);
uint32_t wmwl_test_scene_window_at(uint64_t handle, int32_t x, int32_t y);
uint32_t wmwl_test_scene_surface_at(uint64_t handle, int32_t x, int32_t y);
struct wl_resource *output_res_for_client(WmwlHost *h, struct wl_client *client);
void output_send_mode(WmwlHost *h);
/* Re-send geometry/mode/scale/done to every bound wl_output. */
void output_send_state(WmwlHost *h);
/* Apply one nested output configuration (wlr-output-management equivalent). */
int32_t wmwl_apply_output_config(uint64_t handle, int32_t enabled, int32_t width,
                                 int32_t height, int32_t refresh_milli,
                                 int32_t x, int32_t y, int32_t transform,
                                 int32_t scale);
uint64_t wmwl_open(const uint8_t *name, size_t name_len);
uint64_t wmwl_open_headless(const uint8_t *name, size_t name_len, int32_t width, int32_t height);
uint64_t wmwl_open_headless_deferred(const uint8_t *name, size_t name_len, int32_t width, int32_t height);
void wmwl_close(uint64_t handle);
int32_t wmwl_fd(uint64_t handle);
int32_t wmwl_flush(uint64_t handle);
int32_t wmwl_socket_name(uint64_t handle, uint8_t *out, size_t cap);
int32_t wmwl_screen(uint64_t handle, WmwlScreen *out);
int32_t wmwl_poll_event(uint64_t handle, WmwlEvent *ev);
int32_t wmwl_output_scale(uint64_t handle);
uint32_t wmwl_outputs(uint64_t handle, WmwlOutput *out, size_t out_len);
int32_t wmwl_test_child_env(uint64_t handle);

/* --- backend/wayland/hostwin/hostwin_host.blood: parent (outer compositor) window side: registry, seat, pointer/keyboard, EGL host surface, cursor --- */
void host_ensure_cursor(WmwlHost *h);
void host_refresh_scale(WmwlHost *h);
void host_parent_output_scale(WmwlParentOutput *output, int32_t factor);
void host_parent_output_membership(WmwlHost *h, struct wl_output *proxy, int entered);
int host_apply_toplevel_configure(WmwlHost *h, int32_t w, int32_t ht);
int host_request_close(WmwlHost *h);
void host_key(WmwlHost *h, uint32_t evdev, int pressed);
/* Same as host_key with the original source event timestamp (monotonic ms).
 * host_key stamps the current time for callers without a source timestamp. */
void host_key_at(WmwlHost *h, uint32_t evdev, int pressed, uint32_t time);
/* Route a key through the already-selected keyboard device (virtual
 * keyboard path; physical host_key selects the physical device first). */
void wmwl_hostwin_key_active(WmwlHost *h, uint32_t evdev, int pressed);
void wmwl_hostwin_key_active_at(WmwlHost *h, uint32_t evdev, int pressed,
                                uint32_t time);
void host_pointer_absolute(WmwlHost *h, double x, double y);
void host_pointer_motion(WmwlHost *h, double x, double y);
void host_pointer_motion_full(WmwlHost *h, double x, double y, double dx, double dy,
                              double dx_unaccel, double dy_unaccel, uint64_t time);
void host_pointer_button(WmwlHost *h, uint32_t button, int pressed);
int host_connect(WmwlHost *h);
void host_outputs_disconnect(WmwlHost *h);
int32_t wmwl_set_cursor(uint64_t handle, uint32_t shape);
int32_t wmwl_set_cursor_config(uint64_t handle, const uint8_t *theme, int32_t size);
int32_t wmwl_test_cursor_pixels(uint32_t shape, uint32_t *out, size_t out_len);

/* Blood-callable hooks: the C host calls back into Blood for these decisions.
 * The slots are process-global and NULL until host_hooks_install
 * (backend/wayland/core/wayland.blood) runs; callers keep a correct fallback for that window. */
typedef uint32_t (*WmwlBufferModeFn)(uint32_t kind, uint32_t format, uint32_t solid_argb);
typedef uint64_t (*WmwlIdleDecideFn)(uint64_t now, uint64_t last_activity, uint64_t timeout,
                                    uint32_t inhibited, uint32_t idled);
typedef int32_t (*WmwlFractionalScaleFn)(int32_t scale);
typedef uint32_t (*WmwlCursorShapeFn)(uint32_t shape);
typedef uint32_t (*WmwlCursorKindFn)(uint32_t shape);
typedef int32_t (*WmwlCursorNameFn)(uint32_t kind, uint32_t index, uint8_t *out, size_t cap);
typedef uint32_t (*WmwlModsMaskFn)(uint32_t shift, uint32_t caps, uint32_t ctrl,
                                   uint32_t mod1, uint32_t mod2, uint32_t mod3,
                                   uint32_t mod4, uint32_t mod5);
typedef uint32_t (*WmwlLockFocusFn)(uint32_t locked, uint32_t lock_surface, uint32_t requested);
typedef uint32_t (*WmwlPopupMemberFn)(uint32_t grab_idx, uint32_t target_idx,
                                      const WmwlPopupNode *nodes, size_t nodes_len);
/* Installed by wmwl_set_popup_hooks; the hook pointer lives in BLOOD_SLOT_XDG. */
typedef uint32_t (*WmwlConfigureTrackFn)(uint32_t *pending, size_t capacity,
                                         uint32_t count, uint32_t serial);
typedef int32_t (*WmwlConfigureConsumeFn)(uint32_t *pending, size_t capacity,
                                          uint32_t count, uint32_t serial);
typedef uint64_t (*WmwlSelectionStepFn)(uint32_t owner, uint32_t ev);
typedef uint64_t (*WmwlSelectionOwnerFn)(uint32_t owner, uint32_t ev, uint32_t primary);
typedef uint32_t (*WmwlSelectionReceivesFn)(uint32_t primary, uint32_t kind);
typedef int32_t (*WmwlSelectionMimeFn)(const uint8_t *offered, size_t offered_len,
                                       const uint8_t *requested, size_t requested_len);
typedef uint64_t (*WmwlDndFocusFn)(uint32_t current, uint32_t target);
typedef uint32_t (*WmwlDndDropFn)(uint32_t has_target, uint32_t has_source);
extern WmwlBufferModeFn g_wmwl_buffer_mode;
extern WmwlIdleDecideFn g_wmwl_idle_decide;
extern WmwlFractionalScaleFn g_wmwl_fractional_scale;
extern WmwlCursorShapeFn g_wmwl_cursor_shape;
extern WmwlCursorKindFn g_wmwl_cursor_kind;
extern WmwlCursorKindFn g_wmwl_cursor_kind_builtin;
extern WmwlCursorNameFn g_wmwl_cursor_name;
extern WmwlLockFocusFn g_wmwl_lock_focus;
void wmwl_set_hooks(WmwlBufferModeFn buffer_mode, WmwlIdleDecideFn idle,
                    WmwlFractionalScaleFn fractional);
void wmwl_set_cursor_hooks(WmwlCursorShapeFn shape, WmwlCursorKindFn kind,
                          WmwlCursorKindFn kind_builtin, WmwlCursorNameFn name);
void wmwl_set_mod_hooks(WmwlModsMaskFn mods);
void wmwl_set_lock_hooks(WmwlLockFocusFn lock);
void wmwl_set_popup_hooks(WmwlPopupMemberFn popup);
void wmwl_set_configure_hooks(WmwlConfigureTrackFn track, WmwlConfigureConsumeFn consume);
void wmwl_set_selection_hooks(WmwlSelectionStepFn step, WmwlSelectionOwnerFn owner,
                              WmwlSelectionReceivesFn receives, WmwlSelectionMimeFn mime,
                              WmwlDndFocusFn dnd_focus, WmwlDndDropFn dnd_drop);

/* --- backend/wayland/surface/surface_host.blood: wl_surface/compositor/region state plus subcompositor/subsurfaces --- */
/* Effective synchronized-subsurface rule (own flag or synchronized parent
 * chain). */
int surface_effectively_sync(WmwlSurface *s);
/* Global buffer origin of a surface: root WM content origin minus window
 * geometry, or a subsurface's parent-relative position (also mirrored into
 * child->sx/sy so existing coordinate consumers stay correct). */
void surface_origin(WmwlSurface *s, int32_t *x, int32_t *y);
void surface_sync_origins(WmwlHost *h);
/* Input region test in surface-local coordinates. */
int surface_accepts_input_local(WmwlSurface *s, int32_t lx, int32_t ly);
/* Topmost root owning a subsurface chain (WM window id / role queries). */
WmwlSurface *surface_root(WmwlSurface *s);
/* Drop/finish a surface's queued subsurface state safely on teardown. */
void surface_send_frame_done(WmwlSurface *s, uint32_t time);
void stack_remove(WmwlSurface *s);
void layer_remove(WmwlSurface *s);
void popup_remove(WmwlSurface *s);
void focus_clear_if(WmwlHost *h, WmwlSurface *s);
void surface_emit_destroy(WmwlSurface *s);
void layer_surface_configure_send(WmwlSurface *s);
/* Double-buffered geometry staging and layer placement helpers shared with
 * the xdg/layer dispatch sites. */
int surface_stage_geometry(WmwlSurface *s, int32_t x, int32_t y, int32_t w, int32_t h);
void surface_layer_resolve_size(WmwlSurface *s);
void layer_surface_place(WmwlSurface *s);
/* Mirror layer policy fields between a live surface and Blood's
 * LayerHostState record. */
void layer_host_state_read(const WmwlSurface *s, LayerHostState *out);
void layer_host_state_write(WmwlSurface *s, const LayerHostState *state);
/* Run the set_layer request handler against a layer surface; returns 1 when a
 * layer surface was handled. The v1 request dispatch and the native test
 * entry share this path. */
int32_t layer_surface_request_layer(WmwlSurface *s, uint32_t layer);
/* Track an xdg configure serial; ack_configure consumes it once. */
void surface_track_configure(WmwlSurface *s, uint32_t serial);
int surface_consume_configure_serial(WmwlSurface *s, uint32_t serial);
/* Compositor-chosen layer size when the client asked for 0 on both anchored
 * edges; int64 arithmetic clamped to [1, INT32_MAX]. */
int32_t layer_resolved_size(int32_t total, int32_t margin_a, int32_t margin_b);
int32_t layer_clamp_coord(int64_t value);
int32_t surface_scale(WmwlSurface *s);
int32_t surface_geo_x(WmwlSurface *s);
int32_t surface_geo_y(WmwlSurface *s);
int32_t surface_logical_w(WmwlSurface *s);
int32_t surface_logical_h(WmwlSurface *s);
/* Whether (x, y) in output coordinates is inside the surface's committed
 * input region (infinite when no region was ever set). */
int surface_accepts_input(WmwlSurface *s, int32_t x, int32_t y);
void compositor_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void surface_host_register(WmwlHost *h);
void surface_host_teardown(WmwlHost *h);
void subcompositor_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
int32_t wmwl_test_geometry_select(int32_t has_geometry, int32_t geo, int32_t buffer_len, int32_t scale, int32_t fallback);

/* --- backend/wayland/surface/xdg_host.blood: xdg-shell server side: wm_base, surface, toplevel, popup, positioner --- */
void xdg_host_register(WmwlHost *h);
void xdg_host_teardown(WmwlHost *h);
void toplevel_configure_send(WmwlSurface *s);
void popup_place(WmwlSurface *s);
void popup_configure_send(WmwlSurface *s);
int popup_within_grab(WmwlHost *h, WmwlSurface *s);
int32_t wmwl_test_popup_member(uint32_t grab_idx, uint32_t target_idx,
                               const WmwlPopupNode *nodes, size_t nodes_len);
int32_t wmwl_test_popup_member_fallback(uint32_t grab_idx, uint32_t target_idx,
                                        const WmwlPopupNode *nodes, size_t nodes_len);
void popup_grab_end(WmwlHost *h, int dismissed);
void popup_grab_forget(WmwlHost *h, WmwlSurface *s);
void popup_dismiss_tree(WmwlHost *h, WmwlSurface *root);
void xdg_wm_base_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
int32_t wmwl_test_positioner_solve(int32_t width, int32_t height, int32_t ax, int32_t ay, int32_t aw, int32_t ah, uint32_t anchor, uint32_t gravity, uint32_t constraint, int32_t ox, int32_t oy, int32_t tx, int32_t ty, int32_t tw, int32_t th, WmwlRect *out);

/* --- backend/wayland/input/input_host.blood and backend/wayland/touch/touch_host.blood: xkb, seat, focus routing and touch/pointer senders --- */
uint16_t x11_mods_of(struct xkb_state *st);
/* Replace the physical keyboard device keymap (takes ownership of km). When
 * the physical device is active the active view and clients are updated. */
void keymap_set(WmwlHost *h, struct xkb_keymap *km);
void xkb_init_default(WmwlHost *h);
/* Per-device keyboard selection: virtual keyboards get independent keymap,
 * xkb state, serialized text and modifier state; physical input resuming or a
 * virtual keyboard disappearing restores/selects the physical device view. */
void wmwl_keyboard_physical_select(WmwlHost *h);
void wmwl_keyboard_physical_modifiers(WmwlHost *h, uint32_t depressed,
                                      uint32_t latched, uint32_t locked,
                                      uint32_t group);
void wmwl_keyboard_physical_modifiers_deferred(WmwlHost *h, uint32_t depressed,
                                               uint32_t latched, uint32_t locked,
                                               uint32_t group);
void wmwl_keyboard_sync_active_mods(WmwlHost *h);
uint64_t wmwl_keyboard_virtual_create(WmwlHost *h);
void wmwl_keyboard_virtual_destroy(WmwlHost *h, uint64_t device);
void wmwl_keyboard_virtual_set_keymap(WmwlHost *h, uint64_t device,
                                      struct xkb_keymap *km);
void wmwl_keyboard_virtual_select(WmwlHost *h, uint64_t device);
void wmwl_keyboard_virtual_modifiers(WmwlHost *h, uint64_t device,
                                     uint32_t depressed, uint32_t latched,
                                     uint32_t locked, uint32_t group);
/* Apply a configured keyboard layout to the host seat keymap (rules/layout/
 * variant/options/model, NUL optional fields), rebuild it through
 * xkb_keymap_new_from_names, re-send wl_keyboard.keymap to every existing
 * keyboard client (and the input-method grab) and use it for WM keysym
 * translation. Returns 1 on success, 0 when the layout cannot be compiled
 * (the previous keymap stays active). */
int32_t wmwl_set_keyboard_layout(uint64_t handle,
                                 const uint8_t *rules, size_t rules_len,
                                 const uint8_t *layout, size_t layout_len,
                                 const uint8_t *variant, size_t variant_len,
                                 const uint8_t *options, size_t options_len,
                                 const uint8_t *model, size_t model_len);
int32_t wmwl_test_keyboard_raw_keysym(uint64_t handle, uint32_t evdev);
/* Native regression hook: maps a focused real client, verifies a layout
 * switch rebuilds the host keymap, re-sends wl_keyboard.keymap to that client
 * and updates WM raw keysym translation (including caps:swapescape). */
int32_t wmwl_test_keyboard_layout(uint64_t handle);
/* Focused-client regression hook: virtual keyboard keymap uploads select
 * their device, destroy/disconnect/physical activity restores the physical
 * keymap, and simultaneous virtual keyboards keep independent state. */
int32_t wmwl_test_input_host_virtual_keymap(uint64_t handle);
/* Level-0 (unshifted) keysym for WM binding chords; see backend/wayland/input/input_host.blood. */
struct xkb_state;
struct xkb_keymap;
xkb_keysym_t xkb_raw_keysym(WmwlHost *h, uint32_t keycode);
void send_keymap_to(WmwlHost *h, struct wl_resource *kbd);
void surface_focus_leave(WmwlHost *h, WmwlSurface *s);
void keyboard_focus_update(WmwlHost *h);
/* Layer-shell keyboard focus policy (mirrors layer_focus_policy in
 * backend/wayland/core/wayland.blood) and the reconciliation that gives exclusive layer menus the
 * keyboard. */
int layer_focus_policy(uint32_t layer, uint32_t interactivity, int mapped, int user_request);
void layer_focus_reconcile(WmwlHost *h);
void layer_focus_user_request(WmwlHost *h, WmwlSurface *s);
int layer_exclusive_focused(WmwlHost *h);
void pointer_focus_update(WmwlHost *h, int motion);
/* Topmost mapped toplevel whose visible border ring (outer rect minus content
 * surface) contains the point, or NULL when content/bars/layers/popups win.
 * Border-ring presses are claimed by the WM and never forwarded to clients. */
WmwlSurface *wmwl_border_ring_surface_at(WmwlHost *h, int32_t x, int32_t y);
void pointer_button_send(WmwlHost *h, uint32_t button, int pressed);
void key_send_to_focus(WmwlHost *h, uint32_t evdev_code, int pressed);
void key_send_to_focus_at(WmwlHost *h, uint32_t evdev_code, int pressed,
                          uint32_t time);
int shortcut_repeat(void *data);
void shortcut_cancel(WmwlHost *h);
int key_policy_defer(WmwlHost *h, uint32_t evdev_code, int pressed);
int key_policy_defer_at(WmwlHost *h, uint32_t evdev_code, int pressed,
                        uint32_t time);
void modifiers_send(WmwlHost *h);
void seat_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void seat_capabilities_update(WmwlHost *h);
/* Touch focusing/delivery (backend/wayland/touch/touch_host.blood). Parent wl_touch and DRM
 * libinput both feed these; inner wl_touch resources receive version-gated
 * events and clients without wl_touch get pointer-button emulation. */
void touch_resource_create(WmwlHost *h, struct wl_client *client,
                           uint32_t version, uint32_t id);
void touch_host_register(WmwlHost *h);
void touch_host_teardown(WmwlHost *h);
void host_touch_down(WmwlHost *h, int32_t id, uint32_t time, double x, double y);
void host_touch_motion(WmwlHost *h, int32_t id, uint32_t time, double x, double y);
void host_touch_up(WmwlHost *h, int32_t id, uint32_t time);
void host_touch_frame(WmwlHost *h);
void host_touch_cancel(WmwlHost *h);
void host_touch_shape(WmwlHost *h, int32_t id, wl_fixed_t major, wl_fixed_t minor);
void host_touch_orientation(WmwlHost *h, int32_t id, wl_fixed_t orientation);
void touch_surface_gone(WmwlHost *h, WmwlSurface *s);
void touch_lock_reset(WmwlHost *h);
int32_t wmwl_touch_enable(uint64_t handle, int32_t on);
int32_t wmwl_touch_pending_take(uint64_t handle, uint32_t win, WmwlTouchPending *out);
int32_t wmwl_touch_verdict(uint64_t handle, int32_t slot, int32_t outcome);
void text_input_focus_update(WmwlHost *h, WmwlSurface *target);
void text_input_surface_gone(WmwlHost *h, WmwlSurface *s);
void text_input_popup_sync_surface(WmwlHost *h, WmwlSurface *s);
void text_input_popups_reposition(WmwlHost *h);
/* Client cursor state (backend/wayland/input/input_host.blood): wl_pointer.set_cursor stores the
 * surface/hotspot per main seat; rendering overlays the committed surface and
 * host cursor code hides the outer cursor while it is effective. */
WmwlBuffer *cursor_surface_committed_buffer(WmwlSurface *s);
void cursor_surface_logical_size(WmwlSurface *s, WmwlBuffer *b,
                                 int32_t *logical_w, int32_t *logical_h);
int32_t cursor_clamp_hotspot(int32_t hotspot, int32_t logical_extent);
/* 0 = compositor shape cursor, 1 = client surface cursor, 2 = hidden. */
int client_cursor_presentation(WmwlHost *h);
void cursor_apply_app_shape(WmwlHost *h, uint32_t shape, uint32_t kind);
void cursor_surface_sync(WmwlHost *h, int notify_capture);
void cursor_presentation_changed(WmwlHost *h);
/* wlr-gamma-control + live output registry (Blood FFI hosts) */
void wmwl_gamma_register(uint64_t host, uint64_t display);
void wmwl_gamma_teardown(uint64_t host);
void wmwl_output_registry_register(uint64_t resource);
void wmwl_output_registry_unregister(uint64_t resource);
/* ext-image-copy-capture-v1 + ext-image-capture-source-v1 (backend/wayland/capture/image_capture_host.blood) */
void image_capture_register(WmwlHost *h);
void image_capture_teardown(WmwlHost *h);
void image_capture_toplevel_gone(WmwlHost *h, uint32_t surface_id);
void image_capture_cursor_changed(WmwlHost *h);
void image_capture_pointer_motion(WmwlHost *h);
void image_capture_output_changed(WmwlHost *h);
/* wp_drm_lease_v1 (backend/drm/drm_lease_host.blood + backend/drm/drm_host_impl.blood hardware bridge) */
void drm_lease_finish_all(void);
void drm_lease_refresh(void);
void drm_lease_register(WmwlHost *h, struct wl_display *display);
void drm_lease_teardown(WmwlHost *h);
void drm_lease_test_offer(WmwlHost *h, uint32_t connector_id);
int wmwl_drm_lease_has_card(void);
int wmwl_drm_lease_discovery_fd(void);
int32_t wmwl_drm_lease_connector_count(void);
int32_t wmwl_drm_lease_connector_info(int32_t index, uint32_t *id,
                                      char *name, size_t name_cap,
                                      char *desc, size_t desc_cap);
int32_t wmwl_drm_lease_create(const uint32_t *connector_ids, uint32_t count, uint32_t *lessee_id);
void wmwl_drm_lease_revoke(uint32_t lessee_id);
/* wp_security_context_manager_v1 (backend/wayland/protocol/security_context.blood) */
void security_context_register(uint64_t host, struct wl_display *display,
                               struct wl_event_loop *loop);
void security_context_teardown(uint64_t host, struct wl_display *display,
                               struct wl_event_loop *loop);
uint32_t wmwl_security_context_accepted(uint64_t handle);
uint32_t wmwl_security_context_clients(uint64_t handle);
/* Sandbox metadata (wp_security_context_v1) for the WM/policy layer. Both
 * return a bitmask: 1 = sandbox_engine, 2 = app_id, 4 = instance_id; 0 when
 * the window/client is unsandboxed or unknown. Output buffers receive a
 * NUL-terminated string (empty when the field is absent). The window variant
 * resolves the wl_client owning that mapped Wayland surface; the indexed
 * variant walks currently connected sandboxed clients. */
uint32_t wmwl_security_context_window_meta(uint64_t handle, uint32_t win,
                                           uint8_t *sandbox_engine, size_t engine_cap,
                                           uint8_t *app_id, size_t app_id_cap,
                                           uint8_t *instance_id, size_t instance_cap);
uint32_t wmwl_security_context_client_meta(uint64_t handle, uint32_t index,
                                           uint8_t *sandbox_engine, size_t engine_cap,
                                           uint8_t *app_id, size_t app_id_cap,
                                           uint8_t *instance_id, size_t instance_cap);
/* ext-foreign-toplevel handle -> surface id (0 when not a live handle). */
uint32_t toplevel_ext_surface_for_handle(struct wl_resource *handle_res);
int32_t host_cursor_bitmap_rgba(WmwlHost *h, uint8_t *out, size_t cap);
/* Current effective cursor image as RGBA8 (top-down rows, premultiplied
 * alpha, matching the wl_cursor surface pixels). When an effective client
 * cursor surface exists the committed cursor buffer/tree is exported at
 * surface logical size (shm, solid and dmabuf sources; dmabuf pixels are
 * rendered from their EGLImage into an offscreen framebuffer); otherwise the
 * configured xcursor theme when readable and the built-in glyph are used.
 * Explicitly hidden cursors return 0. Passing out == NULL only queries the
 * dimensions/hotspot; returns 1 when an image is available. */
int32_t host_cursor_rgba(WmwlHost *h, uint8_t *out, size_t cap,
                         int32_t *width, int32_t *height,
                         int32_t *hot_x, int32_t *hot_y);
const uint16_t *gamma_table_current(uint64_t host);
uint32_t gamma_generation(uint64_t host);
int32_t wmwl_gamma_active(uint64_t handle);
int32_t wmwl_gamma_generation(uint64_t handle);
int32_t wmwl_gamma_table(uint64_t handle, uint16_t *out, size_t out_len);
int im_keyboard_grab_active(WmwlHost *h);
void im_keyboard_grab_key(WmwlHost *h, uint32_t evdev, int pressed, uint32_t time);
void im_keyboard_grab_modifiers(WmwlHost *h);
void gestures_register(WmwlHost *h, struct wl_display *display);
void gestures_teardown(WmwlHost *h);
void gestures_host_global(WmwlHost *h, struct wl_registry *reg, uint32_t name,
                          uint32_t version, struct wl_pointer *host_pointer);
void gestures_host_attach(WmwlHost *h, struct wl_pointer *host_pointer);
void gestures_host_disconnect(WmwlHost *h);
void gestures_pointer_gone(WmwlPtr *p);
void host_gesture_swipe_begin(WmwlHost *h, uint32_t time, uint32_t fingers);
void host_gesture_swipe_update(WmwlHost *h, uint32_t time, wl_fixed_t dx, wl_fixed_t dy);
void host_gesture_swipe_end(WmwlHost *h, uint32_t time, int cancelled);
void host_gesture_pinch_begin(WmwlHost *h, uint32_t time, uint32_t fingers);
void host_gesture_pinch_update(WmwlHost *h, uint32_t time, wl_fixed_t dx, wl_fixed_t dy,
                               wl_fixed_t scale, wl_fixed_t rotation);
void host_gesture_pinch_end(WmwlHost *h, uint32_t time, int cancelled);
void host_gesture_hold_begin(WmwlHost *h, uint32_t time, uint32_t fingers);
void host_gesture_hold_end(WmwlHost *h, uint32_t time, int cancelled);
void tablet_register(WmwlHost *h);
void tablet_teardown(WmwlHost *h);
void tablet_host_disconnect(WmwlHost *h);
void tablet_host_global(WmwlHost *h, struct wl_registry *reg, uint32_t name, uint32_t version);
void tablet_host_attach(WmwlHost *h);
int32_t host_tablet_add(WmwlHost *h, const char *name, uint32_t vid, uint32_t pid,
                        const char *path, uint32_t bustype);
void host_tablet_remove(WmwlHost *h, int idx);
void host_tablet_tool_remove(WmwlHost *h, int idx);
void host_tablet_pad_remove(WmwlHost *h, int idx);
int32_t host_tablet_tool_add(WmwlHost *h, uint32_t type, uint64_t serial,
                             uint64_t wacom_id, uint32_t caps_mask);
int32_t host_tablet_pad_add(WmwlHost *h, const char *path, uint32_t buttons,
                            int has_ring, int has_strip, int has_dial);
void host_tablet_tool_proximity_in(WmwlHost *h, int tool_idx, int tablet_idx,
                                   double x, double y, uint32_t time);
void host_tablet_tool_proximity_out(WmwlHost *h, int tool_idx, uint32_t time);
void host_tablet_tool_motion(WmwlHost *h, int tool_idx, uint32_t time, double x, double y);
void host_tablet_tool_down(WmwlHost *h, int tool_idx, uint32_t time);
void host_tablet_tool_up(WmwlHost *h, int tool_idx, uint32_t time);
void host_tablet_tool_pressure(WmwlHost *h, int tool_idx, uint32_t pressure);
void host_tablet_tool_distance(WmwlHost *h, int tool_idx, uint32_t distance);
void host_tablet_tool_tilt(WmwlHost *h, int tool_idx, wl_fixed_t tx, wl_fixed_t ty);
void host_tablet_tool_rotation(WmwlHost *h, int tool_idx, wl_fixed_t deg);
void host_tablet_tool_slider(WmwlHost *h, int tool_idx, int32_t position);
void host_tablet_tool_wheel(WmwlHost *h, int tool_idx, wl_fixed_t degrees, int32_t clicks);
void host_tablet_tool_button(WmwlHost *h, int tool_idx, uint32_t button, int pressed);
void host_tablet_tool_frame(WmwlHost *h, int tool_idx, uint32_t time);
void host_tablet_pad_button(WmwlHost *h, int pad_idx, uint32_t time, uint32_t button,
                            int pressed);
void host_tablet_pad_enter(WmwlHost *h, int pad_idx, uint32_t time);
void host_tablet_pad_leave(WmwlHost *h, int pad_idx, uint32_t time);
void host_tablet_pad_ring_source(WmwlHost *h, int pad_idx, uint32_t source);
void host_tablet_pad_ring_angle(WmwlHost *h, int pad_idx, wl_fixed_t degrees);
void host_tablet_pad_ring_stop(WmwlHost *h, int pad_idx);
void host_tablet_pad_ring_frame(WmwlHost *h, int pad_idx, uint32_t time);
void host_tablet_pad_strip_source(WmwlHost *h, int pad_idx, uint32_t source);
void host_tablet_pad_strip_position(WmwlHost *h, int pad_idx, uint32_t position);
void host_tablet_pad_strip_stop(WmwlHost *h, int pad_idx);
void host_tablet_pad_strip_frame(WmwlHost *h, int pad_idx, uint32_t time);
void host_tablet_pad_dial_delta(WmwlHost *h, int pad_idx, int32_t value120);
void host_tablet_pad_dial_frame(WmwlHost *h, int pad_idx, uint32_t time);
void host_tablet_pad_mode(WmwlHost *h, int pad_idx, uint32_t time, uint32_t mode);
void tablet_surface_gone(WmwlHost *h, WmwlSurface *s);
void text_input_register(WmwlHost *h);
void text_input_teardown(WmwlHost *h);
WmwlSurface *input_keyboard_target(WmwlHost *h);
void im_keyboard_grab_keymap(WmwlHost *h);
void input_protocols_register(WmwlHost *h);
void input_protocols_teardown(WmwlHost *h);
int32_t wmwl_test_set_touch_capable(uint64_t handle, int32_t on);
int32_t wmwl_test_touch(uint64_t handle);
int32_t wmwl_test_gestures(uint64_t handle);
int32_t wmwl_test_tablet(uint64_t handle);
int32_t wmwl_test_text_input(uint64_t handle);
int32_t wmwl_test_text_input_isolation(uint64_t handle);
int32_t wmwl_test_more_protocol_globals(uint64_t handle);
int32_t wmwl_test_workspace_name(uint64_t handle, uint32_t index,
                                 uint8_t *out, size_t cap);
int32_t wmwl_test_im_popup(uint64_t handle);
int32_t wmwl_test_im_popup_edges(uint64_t handle);
int32_t wmwl_test_image_capture(uint64_t handle);
int32_t wmwl_test_image_capture_cursor(uint64_t handle);
int32_t wmwl_test_image_capture_dmabuf(uint64_t handle);
int32_t wmwl_test_gamma(uint64_t handle);
int32_t wmwl_test_drm_lease(uint64_t handle);
int32_t wmwl_test_drm_lease_errors(uint64_t handle);
int32_t wmwl_test_security_context(uint64_t handle);
int32_t wmwl_test_security_context_meta(uint64_t handle);
int32_t wmwl_test_activation_launch_meta(uint64_t handle);
int32_t wmwl_test_toplevel_drag(uint64_t handle);
int32_t wmwl_test_drm_tablet_tool_type(uint32_t li_type);
uint32_t wmwl_test_drm_tablet_caps(uint32_t flags);
int32_t wmwl_test_drm_tablet_unit(int32_t milli);
int32_t wmwl_test_drm_tablet_axis_coord(int32_t layout_x, int32_t layout_len, int32_t milli);
int32_t wmwl_test_drm_tablet_ring_angle(int32_t milli);
int32_t wmwl_test_drm_tablet_strip_position(int32_t milli);
int32_t wmwl_test_drm_tablet_create_tool(int32_t tablet_idx, uint32_t li_type,
                                         uint64_t serial, uint64_t tool_id,
                                         uint32_t caps_flags);
int32_t wmwl_test_drm_tablet_proximity(int32_t tool_idx, int32_t tablet_idx, int32_t inside,
                                       int32_t nx_milli, int32_t ny_milli,
                                       int32_t width, int32_t height, uint32_t time);
int32_t wmwl_test_drm_tablet_axis(int32_t tool_idx, int32_t nx_milli, int32_t ny_milli,
                                  int32_t width, int32_t height, uint32_t time,
                                  uint32_t flags, int32_t pressure_milli,
                                  int32_t distance_milli, int32_t tilt_x, int32_t tilt_y,
                                  int32_t rotation_milli, int32_t slider_milli,
                                  int32_t wheel_milli, int32_t wheel_clicks);
int32_t wmwl_test_drm_tablet_tip(int32_t tool_idx, int32_t down, uint32_t time);
int32_t wmwl_test_drm_tablet_button(int32_t tool_idx, uint32_t button, int32_t pressed,
                                    uint32_t time);
int32_t wmwl_test_drm_tablet_pad_button(int32_t pad_idx, uint32_t button, int32_t pressed,
                                        uint32_t time);
int32_t wmwl_test_drm_tablet_pad_ring(int32_t pad_idx, int32_t pos_milli, uint32_t time);
int32_t wmwl_test_drm_tablet_pad_strip(int32_t pad_idx, int32_t pos_milli, uint32_t time);
int32_t wmwl_test_drm_tablet_pad_mode(int32_t pad_idx, int32_t mode, uint32_t time);
int32_t wmwl_test_touch_wm(uint64_t handle);
int32_t wmwl_test_toplevel_drag_wm(uint64_t handle);
int32_t wmwl_test_tablet_drm(uint64_t handle);
int32_t wmwl_test_input_protocol_globals(uint64_t handle);
void xkb_teardown(WmwlHost *h);
void input_host_register(WmwlHost *h);
void input_host_teardown(WmwlHost *h);
int32_t wmwl_pointer_location(uint64_t handle, WmwlPoint *out);
uint32_t wmwl_numlock_mask(uint64_t handle);
uint32_t wmwl_test_mods_mask(uint32_t flags);
uint32_t wmwl_test_mods_mask_fallback(uint32_t flags);
int32_t wmwl_warp_pointer(uint64_t handle, int32_t x, int32_t y);
int32_t wmwl_test_inject_key(uint64_t handle, uint32_t keycode, int32_t pressed);
int32_t wmwl_test_inject_key_at(uint64_t handle, uint32_t keycode, int32_t pressed,
                                uint32_t time);
int32_t wmwl_test_inject_pointer(uint64_t handle, int32_t x, int32_t y, uint32_t button, int32_t pressed);
uint32_t wmwl_test_seat_caps(uint64_t handle);
int32_t wmwl_test_key_client_open(uint64_t handle);
int32_t wmwl_test_key_client_count(uint64_t handle);
int32_t wmwl_test_key_burst(uint64_t handle);
int32_t wmwl_test_key_modifier_order(uint64_t handle);
int32_t wmwl_test_key_source_timestamps(uint64_t handle);
int32_t wmwl_test_key_client_reset(uint64_t handle);
int32_t wmwl_test_key_client_inhibit(uint64_t handle, int32_t on);
void wmwl_test_key_client_close(uint64_t handle);
int32_t wmwl_test_drm_key_input(uint64_t handle, uint32_t code, int32_t pressed);
int32_t wmwl_test_drm_key_input_at(uint64_t handle, uint32_t code, int32_t pressed,
                                   uint32_t time);
int32_t wmwl_test_drm_render_delay(uint64_t handle, uint32_t delay_ms);
int32_t wmwl_test_key_delivery(uint64_t handle);
int32_t wmwl_test_drm_led_observer(uint64_t ctx, uint32_t op, uint64_t dev, int32_t value);
int32_t wmwl_test_drm_led_locks(uint64_t handle);
int32_t wmwl_test_drm_led_session(uint64_t handle);
/* Deferred key forwarding policy (backend/wayland/core/wayland.blood wrapper). */
int32_t wmwl_set_key_policy(uint64_t handle, int32_t enabled);
int32_t wmwl_key_result(uint64_t handle, int32_t consumed);
/* Deferred pointer-button forwarding policy (backend/wayland wrapper). */
int32_t wmwl_set_pointer_policy(uint64_t handle, int32_t enabled);
int32_t wmwl_pointer_button_result(uint64_t handle, int32_t consumed);
/* 0 unknown, 1 X11, 2 Wayland, 3 XWayland. */
int32_t wmwl_window_protocol(uint64_t handle, uint32_t win);

/* --- backend/wayland/desktop/desktop_host.blood: layer-shell, idle inhibit/notify,
 * session lock, screencopy --- */
/* Register/teardown the Blood-owned protocol host state and dispatch tables. */
void desktop_host_register(WmwlHost *h);
void desktop_host_teardown(WmwlHost *h);
/* Remaining desktop host policy transitions live in
 * backend/wayland/desktop/desktop_host_policy.blood. */
extern void wmwl_layer_host_set_size(LayerHostState *state, uint32_t w, uint32_t h);
extern uint32_t wmwl_layer_host_set_anchor(LayerHostState *state, uint32_t anchor);
extern uint32_t wmwl_layer_host_set_keyboard(LayerHostState *state, uint32_t ki);
extern void wmwl_layer_host_set_margin(LayerHostState *state, int32_t top, int32_t right,
                                       int32_t bottom, int32_t left);
extern void wmwl_layer_host_set_exclusive(LayerHostState *state, int32_t zone);
extern void wmwl_layer_host_ack(LayerHostState *state);
extern void wmwl_layer_host_configure_sent(LayerHostState *state);
extern void wmwl_layer_host_set_layer(LayerHostState *state, uint32_t layer);
extern uint32_t wmwl_layer_host_arrange(LayerHostState *state, int32_t output_w,
                                        int32_t output_h);
extern void wmwl_layer_host_place(LayerHostState *state, int32_t output_w,
                                  int32_t output_h, int32_t bar_bottom);
extern int32_t wmwl_layer_bar_bottom_candidate(int32_t bar_w, int32_t bar_h,
                                               int32_t bar_y, int32_t current_bottom);
extern uint32_t wmwl_layer_popup_role_ok(uint32_t role);
extern void wmwl_layer_pending_sync(LayerPendingState *state, uint32_t layer);
extern void wmwl_lock_surface_configure(LockSurfaceState *state, uint32_t serial);
extern uint32_t wmwl_lock_surface_ack(LockSurfaceState *state, uint32_t serial);
extern uint32_t wmwl_lock_surface_usable(uint32_t surface_present, uint32_t resource_present);
extern uint32_t wmwl_idle_inhibitor_active(uint32_t surface_bound);
extern int32_t wmwl_idle_timer_delay(uint32_t actions, uint32_t inhibited,
                                     uint32_t hook_ready, uint64_t remaining_ms);
extern uint32_t wmwl_idle_timeout_allowed(uint32_t resource_live, uint32_t inhibited,
                                          uint32_t hook_ready);
extern int32_t wmwl_screencopy_request_plan(int32_t capture_w, int32_t capture_h,
                                            double scale, uint32_t output_region,
                                            int32_t x, int32_t y, int32_t w, int32_t h,
                                            uint32_t manager_version,
                                            uint32_t overlay_cursor,
                                            ScreencopyRequestPlan *out);
extern uint32_t wmwl_screencopy_copy_plan(ScreencopyFrameState *state, uint32_t has_buffer,
                                          uint32_t has_pool, uint32_t has_data,
                                          int32_t frame_w, int32_t frame_h,
                                          int32_t buffer_w, int32_t buffer_h,
                                          int32_t stride, uint32_t format,
                                          int32_t offset, int64_t pool_size);
extern uint32_t wmwl_foreign_props_plan(uint32_t wlr, uint32_t initial);
extern uint32_t wmwl_foreign_announce_allowed(uint32_t existing);
extern uint32_t wmwl_foreign_map_announces(uint32_t role);
extern uint32_t wmwl_foreign_bind_announces(uint32_t in_stack, uint32_t minimized,
                                            uint32_t role);
extern uint32_t wmwl_foreign_announce_output(uint32_t wlr, uint32_t actions);
extern uint64_t wmwl_foreign_handle_step_kind(uint32_t phase, uint32_t wlr,
                                              uint32_t event);
extern uint32_t wmwl_foreign_identifier_next(uint32_t counter);
extern uint64_t wmwl_transient_seat_bind(uint32_t version);
extern uint32_t wmwl_transient_seat_inert_step(uint32_t request);
extern uint32_t wmwl_transient_seat_publish_cookie(uint32_t counter);
extern uint32_t wmwl_transient_seat_global_version(void);
extern uint32_t wmwl_transient_seat_handle_version(void);
extern uint32_t wmwl_transient_seat_manager_version(void);
extern uint32_t wmwl_transient_seat_counter_init(void);
void layer_shell_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
/* Send wl_surface.preferred_buffer_scale/transform (v6+) to every surface. */
void surface_preferred_update_all(WmwlHost *h);
/* Re-arrange layer surfaces: a changed requested size is answered with a new
 * configure, and placement (anchors/margins/size) is re-applied. */
void layer_arrange(WmwlHost *h);
void idle_activity(WmwlHost *h);
void idle_surface_gone(struct wl_resource *surface);
void idle_inhibit_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void idle_notifier_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void session_lock_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void screencopy_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
uint32_t wmwl_layer_infos(uint64_t handle, WmwlLayerInfo *out, size_t out_len);
uint32_t wmwl_test_lock_focus(uint32_t locked, uint32_t lock_surface, uint32_t requested);
uint32_t wmwl_test_lock_focus_fallback(uint32_t locked, uint32_t lock_surface, uint32_t requested);
int32_t wmwl_session_locked(uint64_t handle);
int32_t wmwl_idle_inhibited(uint64_t handle);

/* --- backend/wayland/data/data_host.blood: data device manager, primary selection and drag-and-drop --- */
void data_source_cancelled(WmwlDataSource *src);
/* Shared Blood callback for requests whose only action is resource destruction. */
void wmwl_resource_release(struct wl_client *client, struct wl_resource *resource);

void wm_selection_clear(WmwlHost *h);
void selection_focus_update(WmwlHost *h);
void selection_broadcast(WmwlHost *h, int primary, struct wl_client *except);
void drag_motion(WmwlHost *h);
int drag_offer_end(WmwlHost *h, int dropped);
void drag_drop(WmwlHost *h);
uint64_t wmwl_test_selection_owner_step(uint32_t owner, uint32_t ev, uint32_t primary);
uint64_t wmwl_test_selection_owner_step_fallback(uint32_t owner, uint32_t ev, uint32_t primary);
uint32_t wmwl_test_selection_device_receives(uint32_t primary, uint32_t kind);
uint32_t wmwl_test_selection_device_receives_fallback(uint32_t primary, uint32_t kind);
int32_t wmwl_test_selection_mime_match(const uint8_t *offered, size_t offered_len,
                                       const uint8_t *requested, size_t requested_len);
int32_t wmwl_test_selection_mime_match_fallback(const uint8_t *offered, size_t offered_len,
                                                const uint8_t *requested, size_t requested_len);
uint64_t wmwl_test_dnd_focus_step(uint32_t current, uint32_t target);
uint64_t wmwl_test_dnd_focus_step_fallback(uint32_t current, uint32_t target);
uint32_t wmwl_test_dnd_drop_step(uint32_t has_target, uint32_t has_source);
uint32_t wmwl_test_dnd_drop_step_fallback(uint32_t has_target, uint32_t has_source);
void data_device_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void primary_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void data_control_register(WmwlHost *h);
void data_host_teardown(WmwlHost *h);
uint32_t wmwl_selection_owner(uint64_t handle, int32_t primary);
int32_t wmwl_selection_mimes(uint64_t handle, int32_t primary, uint8_t *out, size_t cap);
int32_t selection_transfer(WmwlHost *h, WmwlDataSource *src, const char *mime, uint8_t *out, size_t cap);
int32_t wmwl_selection_read(uint64_t handle, int32_t primary, const uint8_t *mime, size_t mime_len, uint8_t *out, size_t out_len);
int32_t wmwl_selection_write(uint64_t handle, int32_t primary, const uint8_t *mime, size_t mime_len, const uint8_t *data, size_t data_len);

/* --- backend/wayland/protocol/extra_host.blood: compatibility globals: xdg-decoration,
 * xdg-activation, cursor-shape, fractional-scale --- */
void wmwl_extra_register(uint64_t host, uint64_t display);
void wmwl_extra_teardown(uint64_t host);
void wmwl_fractional_scale_update_all(WmwlHost *h);
int32_t wmwl_test_cursor_shape(uint32_t shape);
uint32_t wmwl_test_cursor_kind(uint32_t shape);
uint32_t wmwl_test_cursor_kind_builtin(uint32_t shape);
int32_t wmwl_test_cursor_name(uint32_t shape, uint8_t *out, size_t cap);
int32_t wmwl_test_cursor_theme(uint64_t handle);

/* --- backend/wayland/desktop/desktop_ext_host.blood: presentation, viewporter, single-pixel, alpha,
 * content-type, fifo, commit-timing, tearing, xdg-output, xdg-dialog,
 * xdg-foreign, xdg-toplevel-drag --- */
void desktop_ext_register(WmwlHost *h);
void desktop_ext_teardown(WmwlHost *h);
/* xdg-toplevel-drag-v1 integration (backend/wayland/desktop/desktop_ext_host.blood). */
void toplevel_drag_sync(WmwlHost *h);
void toplevel_drag_surface_unmapped(WmwlSurface *s);
void toplevel_drag_source_gone(WmwlDataSource *src);
void toplevel_drag_drag_started(WmwlHost *h, WmwlDataSource *src);
void toplevel_drag_drag_ended(WmwlHost *h, WmwlDataSource *src);
int toplevel_drag_source_reserved(WmwlDataSource *src);
void toplevel_drag_reject_selection(WmwlDataSource *src);
int toplevel_drag_surface_excluded(WmwlHost *h, WmwlSurface *s);
int32_t wmwl_toplevel_drag_enable(uint64_t handle, int32_t on);
int32_t wmwl_toplevel_drag_ack(uint64_t handle, int32_t mode);
void surface_ext_init(WmwlSurface *s);
void surface_ext_free(WmwlSurface *s);
/* Mark extension resource contexts inert before the surface is freed. */
void surface_ext_surface_gone(WmwlSurface *s);
int surface_ext_commit(WmwlSurface *s);
void surface_ext_presented(WmwlSurface *s);
void surface_apply_toplevel(WmwlSurface *s, int attached);
void surface_apply_role(WmwlSurface *s, int attached);
void presentation_present(WmwlHost *h);
void xdg_outputs_update(WmwlHost *h);
void output_heads_broadcast(WmwlHost *h);
void toplevel_ext_register(WmwlHost *h);
/* wlr-output-management/power (backend/wayland/output/output_host.blood). */
void output_ext_register(WmwlHost *h);
void output_ext_teardown(WmwlHost *h);
void toplevel_ext_map(WmwlSurface *s);
void toplevel_ext_unmap(WmwlSurface *s);
void toplevel_ext_props(WmwlSurface *s);
void toplevel_ext_state(WmwlSurface *s);

/* --- backend/wayland/input/input_ext_host.blood: pointer constraints, relative pointer,
 * pointer warp, shortcuts inhibit, virtual keyboard, wlr virtual pointer --- */
void input_ext_register(WmwlHost *h);
void input_ext_teardown(WmwlHost *h);
void pointer_constraint_focus_changed(WmwlHost *h);
void pointer_constraint_commit(WmwlSurface *s);
void pointer_constraints_filter(WmwlHost *h, double *x, double *y, int *locked);
WmwlSurface *pointer_lock_surface(WmwlHost *h);
/* Detach constraint objects from a wl_surface being destroyed; the client
 * objects stay alive (inert) so their later destroy requests remain valid. */
void pointer_constraint_surface_gone(WmwlSurface *s);
void relative_motion_send(WmwlHost *h, double dx, double dy);
void relative_motion_send_full(WmwlHost *h, double dx, double dy, double dx_unaccel,
                               double dy_unaccel, uint64_t time);
void relative_ptrs_pointer_gone(WmwlPtr *p);
int region_clamp(WmwlRegionRect *rects, int count, int32_t *x, int32_t *y);
WmwlRegion *region_of(struct wl_resource *res);
/* Batched pointer axis forwarding (parent wl_pointer and wlr virtual pointer).
 * host_axis_* feed one frame; host_axis_frame delivers it to focused wl_pointer
 * resources with per-resource version gating. */
void drm_scroll_axis(WmwlHost *h, uint32_t source, uint32_t axis, uint32_t time,
                     double amount, double steps120);
void host_axis_add(WmwlHost *h, uint32_t axis, wl_fixed_t value);
void host_axis_add_time(WmwlHost *h, uint32_t axis, wl_fixed_t value, uint32_t time);
void host_axis_set_source(WmwlHost *h, uint32_t source);
void host_axis_set_stop(WmwlHost *h, uint32_t axis, uint32_t time);
void host_axis_set_discrete(WmwlHost *h, uint32_t axis, int32_t discrete);
void host_axis_set_value120(WmwlHost *h, uint32_t axis, int32_t value120);
void host_axis_set_relative(WmwlHost *h, uint32_t axis, uint32_t direction);
void host_axis_frame(WmwlHost *h);
int32_t wmwl_set_scroll_factor(uint64_t handle, int32_t factor_x10000);

/* --- backend/wayland/surface/dmabuf_host.blood: linux-dmabuf/wl_drm import and explicit sync --- */
void dmabuf_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void wl_drm_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void wl_drm_register_with_device(WmwlHost *h, const char *device);
void syncobj_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void dmabuf_buffer_cleanup(WmwlBuffer *b);
GLuint dmabuf_texture(WmwlBuffer *b);
int sync_surface_ready(WmwlSurface *s);
void sync_pump(WmwlHost *h);
int32_t wmwl_sync_acquire_fd_cb(int32_t fd, uint32_t mask, void *data);
void sync_surface_commit(WmwlSurface *s);
void sync_surface_held_current(WmwlSurface *s);
void sync_surface_presented(WmwlSurface *s);
void sync_surface_reset(WmwlSurface *s);
int dmabuf_format_supported(WmwlHost *h, uint32_t format);
int dmabuf_supported(WmwlHost *h, uint32_t format, uint64_t modifier);
int dmabuf_can_import(WmwlHost *h, uint32_t format, uint64_t modifier);
int32_t wmwl_test_dmabuf_import(uint64_t handle);
int32_t wmwl_test_dmabuf_encode_entry(uint32_t format, uint64_t modifier,
                                      uint8_t *out, size_t cap);
int32_t wmwl_test_dmabuf_encode_device(uint64_t device_bits, uint8_t *out, size_t cap);
int32_t wmwl_test_egl_client_init(uint64_t handle);
void dmabuf_probe(WmwlHost *h);
void dmabuf_register(WmwlHost *h);
void dmabuf_register_for_card(WmwlHost *h, int card_fd, const char *card_path);
void dmabuf_teardown(WmwlHost *h);
void syncobj_init(WmwlHost *h);
void syncobj_teardown(WmwlHost *h);
int32_t wmwl_test_dmabuf(uint64_t handle);
int32_t wmwl_test_dmabuf_feedback_v4(uint64_t handle);
int32_t wmwl_test_dmabuf_set_scanout(uint64_t handle, uint64_t device_bits);
int32_t wmwl_test_dmabuf_seed_formats(uint64_t handle);
int32_t wmwl_test_dmabuf_select_priority(void);
int32_t wmwl_test_wl_drm_enable(uint64_t handle);
int32_t wmwl_test_wl_drm(uint64_t handle);
int32_t wmwl_test_explicit_sync(uint64_t handle);
int32_t wmwl_test_explicit_sync_stall(uint64_t handle);
int32_t wmwl_test_input_protocols(uint64_t handle);
int32_t wmwl_test_presentation(uint64_t handle);
int32_t wmwl_test_viewport(uint64_t handle);
int32_t wmwl_test_xdg_output(uint64_t handle);
int32_t wmwl_test_xdg_foreign(uint64_t handle);
int32_t wmwl_test_data_control(uint64_t handle);
int32_t wmwl_test_foreign_toplevel(uint64_t handle);
int32_t wmwl_test_fifo(uint64_t handle);
int32_t wmwl_test_orphan_buffer(uint64_t handle);
int32_t wmwl_test_csd_subsurface(uint64_t handle);
int32_t wmwl_test_raw_keysym(uint64_t handle);
int32_t wmwl_test_output_management(uint64_t handle);
int32_t wmwl_test_output_power(uint64_t handle);
/* Adversarial Wayland client protocol tests (wayland_adversarial_tests.c). */
int32_t wmwl_test_adv_subsurface(uint64_t handle);
int32_t wmwl_test_adv_popup(uint64_t handle);
int32_t wmwl_test_adv_layer(uint64_t handle);
int32_t wmwl_test_adv_scale(uint64_t handle);
int32_t wmwl_test_adv_input_region(uint64_t handle);
int32_t wmwl_test_adv_buffer_lifecycle(uint64_t handle);
int32_t wmwl_test_adv_shm_pool_resize(uint64_t handle);
int32_t wmwl_test_adv_fifo_timing(uint64_t handle);
int32_t wmwl_test_adv_dmabuf(uint64_t handle);
int32_t wmwl_test_adv_pointer_constraints(uint64_t handle);
int32_t wmwl_test_adv_shortcuts_inhibit(uint64_t handle);
int32_t wmwl_test_adv_activation(uint64_t handle);
int32_t wmwl_test_adv_configure_acks(uint64_t handle);
int32_t wmwl_test_adv_seats_touch(uint64_t handle);
int32_t wmwl_test_adv_toplevel_icon(uint64_t handle);
int32_t wmwl_test_adv_disconnect(uint64_t handle);
int32_t wmwl_test_adv_malformed(uint64_t handle);

/* --- backend/wayland/render/render_host.blood: wl_shm buffers, GLES2 scene renderer (shaders, textures, capture FBO) --- */
/* The wl_buffer implementation is shared with the dmabuf/single-pixel buffer
 * creators (one interface, three backing kinds). */
extern const struct wl_buffer_interface buffer_impl;
void buffer_resource_destroy(struct wl_resource *res);
void buffer_send_release(WmwlBuffer *b);
/* Drop one surface reference after clearing the surface field (may free a
 * buffer whose wl_buffer resource the client already destroyed). */
void buffer_drop_surface_ref(WmwlBuffer *b, WmwlSurface *s);
/* One present completed: hand every still-attached buffer back to its client
 * exactly once. Shared by the nested/headless present path (render) and the
 * DRM backend's present loop. */
void frame_presented(WmwlHost *h);
void render_host_teardown(WmwlHost *h);
int shm_buffer_fits(size_t pool_size, int32_t offset, int32_t stride, int32_t height);
void shm_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
int gl_init(WmwlHost *h);
int gl_ensure(WmwlHost *h);
void draw_quad(WmwlHost *h, float x, float y, float w, float ht, GLuint tex, int mode, float r, float g, float b, float a, int scissor, int scx, int scy, int scw, int sch);
void draw_quad_uv(WmwlHost *h, float x, float y, float w, float ht, GLuint tex, int mode, float r, float g, float b, float a, float u0, float v0, float u1, float v1, int scissor, int scx, int scy, int scw, int sch);
void render_gamma_release(WmwlHost *h);
typedef struct WmwlMirror {
    int enabled;
    int32_t content_w, content_h;
    int32_t fit; /* 0 contain, 1 cover */
} WmwlMirror;

typedef enum CursorPass {
    CURSOR_PASS_NONE,     /* clean capture */
    CURSOR_PASS_CLIENT,   /* parent compositor draws the theme cursor */
    CURSOR_PASS_ALL       /* DRM scanout or explicit cursor capture */
} CursorPass;

void render_output_scene(WmwlHost *h, int width, int height, int x, int y,
                         int transform, double scale, WmwlMirror mirror, CursorPass cursors, WmwlRect repair);
void draw_surface_tree(WmwlHost *h, WmwlSurface *s);
/* Rendered logical size of one surface's content (buffer transform/scale,
 * single-pixel/viewport overrides), used by recursive hit testing. */
void surface_render_size(WmwlSurface *s, int32_t *w, int32_t *h);
void buffer_maybe_free_orphan(WmwlBuffer *b);
int render(WmwlHost *h);
int32_t host_flush(WmwlHost *h, int (*submit)(WmwlHost *));
int32_t wmwl_capture_rgba(uint64_t handle, int32_t x, int32_t y, int32_t w, int32_t ht, uint8_t *out, size_t len);
int32_t wmwl_test_shm_buffer_bounds(int32_t offset, int32_t stride, int32_t height, int32_t pool_size);
int32_t wmwl_test_buffer_mode(int32_t kind, uint32_t format, uint32_t solid_argb);
int32_t wmwl_test_frame_damage(uint64_t handle);
int32_t wmwl_test_present_read(uint64_t handle, uint8_t *out, size_t len);
int capture_scene_with_cursor(WmwlHost *h, int32_t x, int32_t y, int32_t w, int32_t ht,
                              uint8_t *out, CursorPass cursors);
int capture_scene_rgba(WmwlHost *h, int32_t x, int32_t y, int32_t w, int32_t ht, uint8_t *out);
int capture_surface_rgba(WmwlHost *h, WmwlSurface *s, int32_t w, int32_t ht, uint8_t *out);
/* Write a top-down RGBA image (same layout as capture_scene_rgba) into an
 * imported client dmabuf wl_buffer through its EGLImage texture/FBO. */
int32_t wmwl_capture_cache_to_dmabuf(WmwlHost *h, WmwlBuffer *b, int32_t x, int32_t y,
                                     int32_t w, int32_t ht);
int capture_rgba_to_dmabuf(WmwlHost *h, WmwlBuffer *b, int32_t w, int32_t ht,
                           const uint8_t *rgba);
/* Render a committed cursor surface tree (shm/solid/dmabuf nodes) into an
 * offscreen RGBA framebuffer with the same blend/UV mapping as the on-scene
 * cursor overlay. `(box_x, box_y)` is the tree-space top-left of the output
 * image; `out` receives top-down premultiplied RGBA. Returns 0 when GL or a
 * dmabuf EGLImage is unavailable. */
int capture_cursor_tree_rgba(WmwlHost *h, WmwlSurface *root,
                             int32_t box_x, int32_t box_y,
                             int32_t cw, int32_t ch, uint8_t *out);

/* --- backend/wayland/render/bar_host.blood: compositor-drawn bar overlay: fonts/fallback faces, text and fill, draw entry points --- */
void bar_host_register(WmwlHost *h);
void bar_host_teardown(WmwlHost *h);
void fallbacks_clear(WmwlHost *h);
uint32_t wmwl_create_bar(uint64_t handle, int32_t x, int32_t y, int32_t w, int32_t h);
int32_t wmwl_draw_begin(uint64_t handle, uint32_t bar, int32_t w, int32_t h);
int32_t wmwl_draw_rect(uint64_t handle, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t argb);
int32_t wmwl_draw_text(uint64_t handle, int32_t x, int32_t baseline, const uint8_t *text, size_t text_len, uint32_t argb, uint32_t role, int32_t clip_w);
int32_t wmwl_draw_image(uint64_t handle, const uint8_t *rgba, size_t rgba_len, int32_t x, int32_t y, int32_t w, int32_t h);
int32_t wmwl_draw_present(uint64_t handle, uint32_t bar);
int32_t wmwl_fonts_load(uint64_t handle, const uint8_t *text_family, size_t text_family_len, int32_t text_size_x10, const uint8_t *icon_family, size_t icon_family_len, int32_t icon_size_x10);
int32_t wmwl_text_width(uint64_t handle, const uint8_t *text, size_t text_len, uint32_t role);
int32_t wmwl_font_height(uint64_t handle, uint32_t role);
int32_t wmwl_font_ascent(uint64_t handle, uint32_t role);
uint32_t wmwl_test_glyph_index(uint64_t handle, uint32_t role, uint32_t cp);
int32_t wmwl_test_font_available(uint32_t cp);

/* --- backend/x11/xwayland_host.blood: XWayland display reservation, XWM over xcb, xwayland-shell, X11 clipboard bridge --- */
XwlWindow *xwl_win_by_id(WmwlHost *h, uint32_t id);
void xwl_surface_gone(WmwlHost *h, WmwlSurface *s);
void xwayland_shell_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void xwl_surface_serial_committed(WmwlHost *h, WmwlSurface *s);
void xwl_set_input_focus(WmwlHost *h, xcb_window_t xid);
void host_pump_events(WmwlHost *h);
void xwl_process_pending(WmwlHost *h);
void xwl_selection_notify_wayland(WmwlHost *h, int cleared);
uint64_t wmwl_test_xwayland_selection_step(uint32_t owner, uint32_t ev);
uint64_t wmwl_test_xwayland_selection_step_fallback(uint32_t owner, uint32_t ev);
int xwl_init(WmwlHost *h);
void xwl_shutdown(WmwlHost *h);
int32_t xwl_configure_win(WmwlHost *h, XwlWindow *w, int32_t x, int32_t y, int32_t width, int32_t height);
int32_t xwl_map_win(WmwlHost *h, XwlWindow *w);
int32_t xwl_unmap_win(WmwlHost *h, XwlWindow *w);
int32_t xwl_raise_win(WmwlHost *h, XwlWindow *w);
int32_t xwl_focus_win(WmwlHost *h, XwlWindow *w);
int32_t xwl_kill_win(WmwlHost *h, XwlWindow *w);
int32_t xwl_close_win(WmwlHost *h, XwlWindow *w);
int32_t xwl_set_fullscreen_win(WmwlHost *h, XwlWindow *w, int on);
int32_t xwl_set_maximized_win(WmwlHost *h, XwlWindow *w, int vert, int horz);
int32_t xwl_set_border_win(WmwlHost *h, XwlWindow *w, int32_t width, uint32_t argb);
int32_t xwl_read_props_win(WmwlHost *h, XwlWindow *w, WmwlProps *out);
int32_t wmwl_x11_display(uint64_t handle);
int32_t wmwl_x11_ready(uint64_t handle);
int32_t wmwl_xwl_sync_ewmh(uint64_t handle, uint32_t desktop_count, uint32_t current_desktop,
                           const uint8_t *names, size_t names_len,
                           uint32_t desktop_w, uint32_t desktop_h,
                           const uint32_t *workareas, size_t workareas_len,
                           const WmwlEwmhClient *clients, size_t clients_len,
                           uint32_t active_window);
int32_t wmwl_xwl_set_modal_atom(uint64_t handle, uint32_t win, int32_t modal);
int32_t wmwl_x11_start(uint64_t handle);
int32_t wmwl_x11_stop(uint64_t handle);
int32_t wmwl_test_xwayland_clipboard(uint64_t handle);
int32_t wmwl_test_xwayland_clipboard_stream(uint64_t handle);
int32_t wmwl_test_xwayland_clipboard_primary(uint64_t handle);
int32_t wmwl_test_xwayland_clipboard_mime(uint64_t handle);
int32_t wmwl_test_xwayland_dnd(uint64_t handle);
int32_t wmwl_test_xwayland_input(uint64_t handle);
int32_t wmwl_test_xwayland_overlay(uint64_t handle);
int32_t wmwl_test_xwayland_restart(uint64_t handle);
int32_t wmwl_test_xwayland_send_root_message(uint64_t handle, uint32_t window,
                                             const uint8_t *kind, size_t kind_len,
                                             uint32_t d0, uint32_t d1, uint32_t d2,
                                             uint32_t d3);
int32_t wmwl_test_xwayland_displayfd_chunks(const uint8_t *first, size_t n1,
                                            const uint8_t *second, size_t n2);

/* --- backend/wayland/core/core_host.blood + backend/wayland/protocol/extra_host.blood: launch metadata and activation token minting --- */
typedef struct WmwlLaunchMeta {
    uint32_t pid;
    uint8_t startup_id[256];
} WmwlLaunchMeta;
/* Client pid (SO_PEERCRED for Wayland surfaces, _NET_WM_PID for XWayland) and
 * startup id (XWayland _NET_STARTUP_ID or activation-token launch context). */
int32_t wmwl_window_launch_meta(uint64_t handle, uint32_t win, WmwlLaunchMeta *out);
/* Mint a single-use xdg-activation token into the host token ring. The
 * optional startup id is attached to the surface if the child presents the
 * token via xdg_activation_v1.activate. Returns token length or 0. */
int32_t wmwl_activation_token_mint(uint64_t handle, const uint8_t *startup_id,
                                   size_t startup_id_len, uint8_t *out, size_t out_cap);
int32_t wmwl_activation_token_mint_ttl(uint64_t handle, const uint8_t *startup_id,
                                       size_t startup_id_len, int32_t ttl_ms,
                                       uint8_t *out, size_t out_cap);
void wmwl_activation_tokens_prune(WmwlHost *h);

/* --- flat per-window ABI shared by Wayland surfaces, bars and X11 windows
 *     (implemented in Blood by backend/common/window_host.blood) --- */
int32_t wmwl_animate_surface(uint64_t handle, uint32_t win, int32_t x, int32_t y,
    int32_t w, int32_t ht, int32_t target_w, int32_t target_h, int32_t far_x, int32_t far_y);
int32_t wmwl_configure(uint64_t handle, uint32_t win, int32_t x, int32_t y, int32_t w, int32_t ht);
int32_t wmwl_map(uint64_t handle, uint32_t win);
int32_t wmwl_unmap(uint64_t handle, uint32_t win);
int32_t wmwl_set_presented(uint64_t handle, uint32_t win, int32_t visible);
int32_t wmwl_raise(uint64_t handle, uint32_t win);
int32_t wmwl_focus(uint64_t handle, uint32_t win);
int32_t wmwl_kill(uint64_t handle, uint32_t win);
int32_t wmwl_close_win(uint64_t handle, uint32_t win);
int32_t wmwl_set_fullscreen(uint64_t handle, uint32_t win, int32_t on);
int32_t wmwl_set_maximized(uint64_t handle, uint32_t win, int32_t vert, int32_t horz);
int32_t wmwl_set_tiled(uint64_t handle, uint32_t win, int32_t on);
int32_t wmwl_set_border(uint64_t handle, uint32_t win, int32_t width, uint32_t argb);
int32_t wmwl_read_props(uint64_t handle, uint32_t win, WmwlProps *out);

/* --- testclients/wayland_tests.c: selftest and per-feature protocol tests --- */
int32_t wmwl_test_capture(uint64_t handle, uint8_t *out, size_t len);
int32_t wmwl_test_bar_lifecycle(uint64_t handle);
int32_t wmwl_test_border_layout(uint64_t handle);
int32_t wmwl_test_border_get(uint64_t handle, uint32_t win, WmwlBorderInfo *out);
int32_t wmwl_test_color_capture(uint64_t handle);
int32_t wmwl_test_dmabuf_capture(uint64_t handle);
int32_t wmwl_selftest(uint64_t handle);
int32_t wmwl_test_slow_client(uint64_t handle);
int32_t wmwl_test_clipboard(uint64_t handle);
int32_t wmwl_test_popup_placement(uint64_t handle, WmwlRect *out);
int32_t wmwl_test_offset_buffer(uint64_t handle);
int32_t wmwl_test_window_geometry(uint64_t handle);
int32_t wmwl_test_leave_once(uint64_t handle);
int32_t wmwl_test_scene_build(uint64_t handle);
void wmwl_test_scene_release(uint64_t handle);
int32_t wmwl_test_commit_trace(uint64_t handle, WmwlCommitSnapshot *out, size_t out_len);
int32_t wmwl_test_layer_zone(uint64_t handle, WmwlLayerInfo *out, size_t out_len);
int32_t wmwl_test_layer_focus(uint64_t handle);
int32_t wmwl_test_layer_focus_policy(uint32_t layer, uint32_t interactivity, int32_t mapped, int32_t user);
/* Pointer routing to a menu layer surface with a fullscreen shield mapped
 * after it, a resize producing a fresh configure, and a capture showing the
 * shutdown-menu-style client composited below the bar. */
int32_t wmwl_test_layer_menu_pointer(uint64_t handle);
int32_t wmwl_test_layer_resize(uint64_t handle);
int32_t wmwl_test_layer_menu_capture(uint64_t handle);
/* A client re-attaching the buffer it already drew into must be re-uploaded
 * (stale-texture regression). */
int32_t wmwl_test_reattach_redraw(uint64_t handle);
int32_t wmwl_test_damage_partial(uint64_t handle);
int32_t wmwl_test_idle_cycle(uint64_t handle);
int32_t wmwl_test_session_lock(uint64_t handle);
int32_t wmwl_test_spawn_client(uint64_t handle);
int32_t wmwl_test_extra_globals(uint64_t handle);
int32_t wmwl_test_screencopy(uint64_t handle);
int32_t wmwl_test_screencopy_damage(uint64_t handle);
int32_t wmwl_test_axis_forward(uint64_t handle);
int32_t wmwl_test_axis_vptr(uint64_t handle);
int32_t wmwl_test_axis_wheel_buttons(uint64_t handle);

/* --- backend/drm/drm_host_impl.blood: DRM host and policy hooks (backend/drm/wayland_drm.blood) ---
 * The host reports raw mode/layout/lid/connector/display data; Blood decides
 * the policy. The slots are process-global and start NULL; every call site
 * keeps a correct C fallback for that window. */
typedef struct WmDrmModeInfo {
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;
    uint32_t preferred; /* 1 when DRM_MODE_TYPE_PREFERRED */
    uint32_t index;
    uint32_t pad;
} WmDrmModeInfo;

typedef struct WmDrmRelayoutInput {
    uint32_t enabled;
    int32_t width;
    int32_t height;
    int32_t pad;
} WmDrmRelayoutInput;

typedef uint32_t (*WmwlDrmAssignCrtcsFn)(uint32_t crtc_count,
    const uint32_t *cand_masks, size_t cand_masks_len,
    const int32_t *preferred, size_t preferred_len,
    int32_t *out, size_t out_len);
typedef int32_t (*WmwlDrmBestModeFn)(const WmDrmModeInfo *modes, size_t count);
typedef uint64_t (*WmwlDrmRelayoutFn)(const WmDrmRelayoutInput *in, size_t count,
                                      int32_t *out_x, size_t out_x_len);
typedef int32_t (*WmwlDrmLidAggregateFn)(uint32_t known_mask, uint32_t closed_mask);
typedef int32_t (*WmwlDrmConnectorNameFn)(uint32_t type, uint32_t id, uint8_t *out, size_t cap);
typedef uint32_t (*WmwlDrmConnectorInternalFn)(uint32_t type);
typedef uint32_t (*WmwlDrmCardNameFn)(const uint8_t *name, size_t len);
typedef uint32_t (*WmwlDrmSortPathsFn)(uint8_t *paths, size_t paths_len,
                                       uint32_t stride, uint32_t count);
void wmwl_set_drm_hooks(WmwlDrmAssignCrtcsFn assign_crtcs,
                        WmwlDrmBestModeFn best_mode,
                        WmwlDrmRelayoutFn relayout,
                        WmwlDrmLidAggregateFn lid_aggregate,
                        WmwlDrmConnectorNameFn connector_name,
                        WmwlDrmConnectorInternalFn connector_internal,
                        WmwlDrmCardNameFn card_name,
                        WmwlDrmSortPathsFn sort_paths);

/* C reference/fallback and live-hook entry points used by native tests. */
uint32_t wmwl_test_drm_match_crtcs(uint32_t crtc_count, uint32_t head_count,
    const uint32_t *cand_masks, size_t cand_masks_len,
    const int32_t *preferred, size_t preferred_len,
    int32_t *out, size_t out_len);
uint32_t wmwl_test_drm_match_crtcs_fallback(uint32_t crtc_count, uint32_t head_count,
    const uint32_t *cand_masks, size_t cand_masks_len,
    const int32_t *preferred, size_t preferred_len,
    int32_t *out, size_t out_len);
int32_t wmwl_test_drm_best_mode(const WmDrmModeInfo *modes, size_t modes_len, uint32_t count);
int32_t wmwl_test_drm_best_mode_fallback(const WmDrmModeInfo *modes, size_t modes_len, uint32_t count);
uint64_t wmwl_test_drm_relayout(const WmDrmRelayoutInput *in, size_t in_len,
                                uint32_t count, int32_t *out_x, size_t out_x_len);
uint64_t wmwl_test_drm_relayout_fallback(const WmDrmRelayoutInput *in, size_t in_len,
                                         uint32_t count, int32_t *out_x, size_t out_x_len);
int32_t wmwl_test_drm_lid_aggregate(uint32_t known_mask, uint32_t closed_mask);
int32_t wmwl_test_drm_lid_aggregate_fallback(uint32_t known_mask, uint32_t closed_mask);
int32_t wmwl_test_drm_connector_name(uint32_t type, uint32_t id, uint8_t *out, size_t cap);
int32_t wmwl_test_drm_connector_name_fallback(uint32_t type, uint32_t id, uint8_t *out, size_t cap);
int32_t wmwl_test_drm_extra_plane_resets(void);
uint32_t wmwl_test_drm_connector_internal(uint32_t type);
uint32_t wmwl_test_drm_connector_internal_fallback(uint32_t type);
uint32_t wmwl_test_drm_card_name(const uint8_t *name, size_t len);
uint32_t wmwl_test_drm_card_name_fallback(const uint8_t *name, size_t len);
uint32_t wmwl_test_drm_sort_paths(uint8_t *paths, size_t paths_len, uint32_t stride, uint32_t count);
uint32_t wmwl_test_drm_sort_paths_fallback(uint8_t *paths, size_t paths_len, uint32_t stride, uint32_t count);

/* GPU profiling workload (scripts/ffi-profile.sh): drive cursor moves through
 * the retained or direct DRM repair path on a headless EGL pbuffer. */
int32_t wmwl_profile_cursor_frames(uint64_t handle, int32_t frames, int32_t retained);

/* Round-trip accounting (benchmarks): awaited event-loop dispatches plus
 * explicit wl_display_roundtrip calls, readable and resettable from Blood via
 * WlHost.round_trips / WlHost.reset_round_trips. Counter only: no behaviour
 * change. */
void wmwl_rt_tick(void);
uint64_t wmwl_round_trips(void);
void wmwl_reset_round_trips(void);

/* Count explicit blocking round trips anywhere in the host. Same macro trick
 * as the X11 host: the macro does not expand inside its own expansion, so the
 * call still reaches the real libwayland function. */
#define wl_display_roundtrip(...) (wmwl_rt_tick(), wl_display_roundtrip(__VA_ARGS__))

/* Route C translation units' event pushes through the activation watcher
 * (the core host's own push_event export stays direct). */
#ifndef WM_WAYLAND_HOST_IMPL
#define push_event(h, ev) wmwl_push_event_activation((h), (ev))
#endif


/* Logical output size (transformed mode / scale, rounded up). */
void wmwl_output_logical_size(const WmwlHost *h, int32_t *w, int32_t *ht);
/* Raw output framebuffer pixel coordinates -> root logical scene point. */
void wmwl_output_raw_to_logical(const WmwlHost *h, double rx, double ry, double *lx, double *ly);
/* Output transform/projection helpers (backend/wayland/core/core_host.blood). */
int32_t wmwl_transform_swaps(int32_t transform);
void wmwl_render_capture_size(int32_t mode_w, int32_t mode_h, int32_t transform,
                              WmwlRenderSize *out);
/* Capture frames follow the visible desktop axes at full pixel density. */
static inline int32_t capture_width(const WmwlHost *h) {
    WmwlRenderSize sz = { h->width, h->height };
    wmwl_render_capture_size(h->width, h->height, h->output_transform, &sz);
    return sz.w;
}
static inline int32_t capture_height(const WmwlHost *h) {
    WmwlRenderSize sz = { h->width, h->height };
    wmwl_render_capture_size(h->width, h->height, h->output_transform, &sz);
    return sz.h;
}
int32_t wmwl_transform_invert(int32_t transform);
void wmwl_transform_point(int32_t transform, double area_w, double area_h,
                          double x, double y, double *ox, double *oy);
void wmwl_output_logical_to_raw(const WmwlHost *h, double lx, double ly,
                                double *rx, double *ry);

#endif /* INSTANTWM_WAYLAND_HOST_H */
