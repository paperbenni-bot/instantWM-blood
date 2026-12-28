/*
 * wayland_drm_tests.c - native DRM/KMS test hooks and independent C policy
 * oracles moved out of the production host translation unit.
 *
 * The live hooks call the installed Blood policy entries. The fallback
 * symbols are test-only independent references used to cross-check the Blood
 * results in backend/drm/wayland_drm_tests.blood; production never compiles them.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_host.h"
#include <xf86drmMode.h>

#define TEST_DRM_MAX_OUTPUTS 8
#define TEST_DRM_MAX_CRTCS 8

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

/* --- CRTC matching ------------------------------------------------------- */

static void test_drm_match_augment(int start,
                                   const uint32_t cand[TEST_DRM_MAX_OUTPUTS][TEST_DRM_MAX_CRTCS],
                                   const int cand_n[TEST_DRM_MAX_OUTPUTS],
                                   int assigned[TEST_DRM_MAX_OUTPUTS],
                                   uint32_t head_count) {
    int parent[TEST_DRM_MAX_OUTPUTS];
    int via[TEST_DRM_MAX_OUTPUTS];
    uint8_t visited[TEST_DRM_MAX_CRTCS];
    int queue[TEST_DRM_MAX_OUTPUTS];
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

static uint32_t test_drm_match_crtcs_ref(uint32_t crtc_count, uint32_t head_count,
                                         const uint32_t *cand_masks,
                                         const int32_t *preferred,
                                         int32_t *out, size_t out_len) {
    if (head_count > TEST_DRM_MAX_OUTPUTS) head_count = TEST_DRM_MAX_OUTPUTS;
    if (crtc_count > TEST_DRM_MAX_CRTCS) crtc_count = TEST_DRM_MAX_CRTCS;
    if (head_count > out_len) head_count = (uint32_t)out_len;
    uint32_t cand[TEST_DRM_MAX_OUTPUTS][TEST_DRM_MAX_CRTCS];
    int cand_n[TEST_DRM_MAX_OUTPUTS];
    int assigned[TEST_DRM_MAX_OUTPUTS];
    for (uint32_t i = 0u; i < head_count; i++) {
        cand_n[i] = 0;
        assigned[i] = -1;
        for (uint32_t k = 0u; k < crtc_count && cand_n[i] < TEST_DRM_MAX_CRTCS; k++) {
            if ((cand_masks[i] & (1u << k)) != 0u) {
                cand[i][cand_n[i]++] = (int)k;
            }
        }
    }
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
        test_drm_match_augment((int)i, cand, cand_n, assigned, head_count);
    }
    for (uint32_t i = 0u; i < head_count; i++) out[i] = assigned[i];
    return head_count;
}

uint32_t wmwl_test_drm_match_crtcs(uint32_t crtc_count, uint32_t head_count,
    const uint32_t *cand_masks, size_t cand_masks_len,
    const int32_t *preferred, size_t preferred_len,
    int32_t *out, size_t out_len) {
    if (head_count > cand_masks_len) head_count = (uint32_t)cand_masks_len;
    if (head_count > preferred_len) head_count = (uint32_t)preferred_len;
    if (head_count > out_len) head_count = (uint32_t)out_len;
    if (head_count > TEST_DRM_MAX_OUTPUTS) head_count = TEST_DRM_MAX_OUTPUTS;
    if (crtc_count > TEST_DRM_MAX_CRTCS) crtc_count = TEST_DRM_MAX_CRTCS;
    if (head_count == 0u) return 0u;
    uint32_t got = wmwl_drm_assign_crtcs(crtc_count, cand_masks, (size_t)head_count,
                                         preferred, (size_t)head_count,
                                         out, (size_t)head_count);
    if (got != head_count) return 0u;
    for (uint32_t i = 0u; i < head_count; i++) {
        if (out[i] < -1 || out[i] >= (int32_t)crtc_count) return 0u;
    }
    return got;
}

uint32_t wmwl_test_drm_match_crtcs_fallback(uint32_t crtc_count, uint32_t head_count,
    const uint32_t *cand_masks, size_t cand_masks_len,
    const int32_t *preferred, size_t preferred_len,
    int32_t *out, size_t out_len) {
    if (head_count > cand_masks_len) head_count = (uint32_t)cand_masks_len;
    if (head_count > preferred_len) head_count = (uint32_t)preferred_len;
    if (head_count > out_len) head_count = (uint32_t)out_len;
    if (head_count == 0u) return 0u;
    return test_drm_match_crtcs_ref(crtc_count, head_count, cand_masks, preferred, out, out_len);
}

/* --- Best mode ----------------------------------------------------------- */

static int32_t test_drm_best_mode_ref(const WmDrmModeInfo *modes, size_t count) {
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

int32_t wmwl_test_drm_best_mode(const WmDrmModeInfo *modes, size_t modes_len, uint32_t count) {
    size_t n = (size_t)count < modes_len ? (size_t)count : modes_len;
    if (modes == NULL || n == 0u) return -1;
    int32_t idx = wmwl_drm_best_mode(modes, n);
    return (idx >= 0 && (size_t)idx < n) ? idx : -1;
}

int32_t wmwl_test_drm_best_mode_fallback(const WmDrmModeInfo *modes, size_t modes_len, uint32_t count) {
    size_t n = (size_t)count < modes_len ? (size_t)count : modes_len;
    return test_drm_best_mode_ref(modes, n);
}

/* --- Relayout ------------------------------------------------------------ */

static uint64_t test_drm_relayout_ref(const WmDrmRelayoutInput *in, size_t count,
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

uint64_t wmwl_test_drm_relayout(const WmDrmRelayoutInput *in, size_t in_len,
                                uint32_t count, int32_t *out_x, size_t out_x_len) {
    size_t n = (size_t)count < in_len ? (size_t)count : in_len;
    if (n > out_x_len) n = out_x_len;
    if (n > 0u && (in == NULL || out_x == NULL)) return 0u;
    uint64_t packed = wmwl_drm_relayout(in, n, out_x, n);
    uint32_t w = (uint32_t)(packed >> 32);
    uint32_t h = (uint32_t)(packed & 0xFFFFFFFFu);
    return (w > 0u && h > 0u) ? packed : 0u;
}

uint64_t wmwl_test_drm_relayout_fallback(const WmDrmRelayoutInput *in, size_t in_len,
                                         uint32_t count, int32_t *out_x, size_t out_x_len) {
    size_t n = (size_t)count < in_len ? (size_t)count : in_len;
    if (n > out_x_len) n = out_x_len;
    if (n > 0u && (in == NULL || out_x == NULL)) return 0u;
    return test_drm_relayout_ref(in, n, out_x, n);
}

/* --- Lid aggregation ----------------------------------------------------- */

static int32_t test_drm_lid_ref(uint32_t known_mask, uint32_t closed_mask) {
    if (known_mask == 0u) return -1;
    return (closed_mask & known_mask) != 0u ? 1 : 0;
}

int32_t wmwl_test_drm_lid_aggregate(uint32_t known_mask, uint32_t closed_mask) {
    return wmwl_drm_lid_aggregate(known_mask, closed_mask);
}

int32_t wmwl_test_drm_lid_aggregate_fallback(uint32_t known_mask, uint32_t closed_mask) {
    return test_drm_lid_ref(known_mask, closed_mask);
}

/* --- Connector names and internal panels --------------------------------- */

static const char *test_drm_connector_type_name_ref(uint32_t type) {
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
    case DRM_MODE_CONNECTOR_VIRTUAL: return "Virtual";
    case DRM_MODE_CONNECTOR_DSI: return "DSI";
    case DRM_MODE_CONNECTOR_DPI: return "DPI";
    default: return "Unknown";
    }
}

int32_t wmwl_test_drm_connector_name(uint32_t type, uint32_t id, uint8_t *out, size_t cap) {
    if (out == NULL || cap == 0u) return -1;
    out[0] = 0;
    int32_t n = wmwl_drm_connector_name(type, id, out, cap - 1u);
    if (n < 0) return -1;
    if ((size_t)n >= cap) n = (int32_t)(cap - 1u);
    out[n] = 0;
    return n;
}

int32_t wmwl_test_drm_connector_name_fallback(uint32_t type, uint32_t id, uint8_t *out, size_t cap) {
    if (out == NULL || cap == 0u) return -1;
    int n = snprintf((char *)out, cap, "%s-%u", test_drm_connector_type_name_ref(type), id);
    if (n < 0) n = 0;
    if ((size_t)n >= cap) n = (int32_t)(cap - 1u);
    return (int32_t)n;
}

uint32_t wmwl_test_drm_connector_internal(uint32_t type) {
    return wmwl_drm_connector_internal(type) != 0u ? 1u : 0u;
}

uint32_t wmwl_test_drm_connector_internal_fallback(uint32_t type) {
    return (type == DRM_MODE_CONNECTOR_eDP || type == DRM_MODE_CONNECTOR_LVDS
        || type == DRM_MODE_CONNECTOR_DSI) ? 1u : 0u;
}

/* --- Card names and path sorting ----------------------------------------- */

static uint32_t test_drm_card_name_ref(const char *sysname) {
    if (sysname == NULL) return 0u;
    if (strncmp(sysname, "card", 4) != 0) return 0u;
    if (sysname[4] == 0) return 0u;
    for (const char *p = sysname + 4; *p != 0; p++) {
        if (*p < '0' || *p > '9') return 0u;
    }
    return 1u;
}

uint32_t wmwl_test_drm_card_name(const uint8_t *name, size_t len) {
    if (name == NULL) return 0u;
    return wmwl_drm_card_name(name, len) != 0u ? 1u : 0u;
}

uint32_t wmwl_test_drm_card_name_fallback(const uint8_t *name, size_t len) {
    if (name == NULL) return 0u;
    char buf[64];
    size_t n = len < sizeof buf - 1u ? len : sizeof buf - 1u;
    memcpy(buf, name, n);
    buf[n] = 0;
    return test_drm_card_name_ref(buf);
}

static int test_drm_cstr_cmp_n(const char *a, const char *b, size_t cap) {
    for (size_t i = 0u; i < cap; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca != cb) return ca < cb ? -1 : 1;
        if (ca == 0u) return 0;
    }
    return 0;
}

uint32_t wmwl_test_drm_sort_paths(uint8_t *paths, size_t paths_len, uint32_t stride, uint32_t count) {
    if (paths == NULL || stride == 0u || count == 0u) return 0u;
    if ((size_t)count * (size_t)stride > paths_len) return 0u;
    uint32_t got = wmwl_drm_sort_paths(paths, paths_len, stride, count);
    if (got != count) return 0u;
    for (uint32_t i = 1u; i < count; i++) {
        const char *a = (const char *)paths + (size_t)(i - 1u) * stride;
        const char *b = (const char *)paths + (size_t)i * stride;
        if (test_drm_cstr_cmp_n(a, b, stride) > 0) return 0u;
    }
    return count;
}

uint32_t wmwl_test_drm_sort_paths_fallback(uint8_t *paths, size_t paths_len,
                                           uint32_t stride, uint32_t count) {
    if (paths == NULL || stride == 0u || count == 0u) return 0u;
    if ((size_t)count * (size_t)stride > paths_len) return 0u;
    for (uint32_t a = 1u; a < count; a++) {
        uint32_t j = a;
        while (j > 0u) {
            uint8_t *prev = paths + (size_t)(j - 1u) * stride;
            uint8_t *cur = paths + (size_t)j * stride;
            if (test_drm_cstr_cmp_n((const char *)prev, (const char *)cur, stride) <= 0) break;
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

/* --- Native ABI regression for the extracted DRM host policy hooks ------- */

typedef struct WmDrmProjectionHeadTest {
    uint32_t enabled;
    uint32_t mirrored;
    int32_t x, y;
    uint32_t width, height;
    int32_t transform;
    int32_t scale_milli;
} WmDrmProjectionHeadTest;

extern uint32_t wmwl_drm_projection_bounds(const WmDrmProjectionHeadTest *heads,
    size_t heads_len, int32_t *out, size_t out_len);
extern uint32_t wmwl_drm_output_enable_step(uint32_t enabled, uint32_t request);
extern uint32_t wmwl_drm_modeset_precheck(uint32_t mode_index, uint32_t mode_count,
    int32_t current_mode, uint32_t active, uint32_t enabled);
extern uint32_t wmwl_drm_render_step(uint32_t gl_ready, uint32_t enabled,
    uint32_t has_egl, uint32_t host_dirty, uint32_t out_dirty, uint32_t flip_pending);
extern uint32_t wmwl_drm_submit_blocking(uint32_t route, uint32_t has_front,
    uint32_t needs_modeset);
extern uint32_t wmwl_drm_commit_plan(uint32_t legacy, uint32_t modeset,
    uint32_t properties_ok);
extern uint32_t wmwl_drm_reprobe_changed(uint32_t keep, uint32_t old_count,
    uint32_t new_count);
extern uint32_t wmwl_drm_connector_usable(uint32_t connected, uint32_t mode_count);
extern uint32_t wmwl_drm_desktop_first_order(const uint32_t *flags, size_t flags_len,
    uint32_t *out, size_t out_len);
extern uint32_t wmwl_drm_card_seat_match(uint32_t device_seat_present,
    const uint8_t *device_seat, size_t device_seat_len,
    const uint8_t *session_seat, size_t session_seat_len);
extern uint32_t wmwl_drm_displaylink_driver(const uint8_t *name, size_t name_len);
extern int32_t wmwl_drm_pick_mode(const WmDrmModeInfo *modes, size_t modes_len,
    uint32_t has_current, uint32_t cur_w, uint32_t cur_h, uint32_t cur_refresh_mhz,
    uint32_t has_refresh, uint32_t refresh_mhz);
extern int32_t wmwl_drm_multi_head_name(const uint8_t *base, size_t base_len,
    const uint8_t *connector, size_t connector_len, uint8_t *out, size_t out_len);
extern uint32_t wmwl_drm_extra_plane_applies(uint32_t possible_crtcs, uint32_t crtc_index);
extern double wmwl_drm_clamp_axis(double value, int32_t origin, int32_t extent);
extern uint32_t wmwl_tablet_bus(const uint8_t *bus, size_t bus_len);

int32_t wmwl_test_drm_policy_hooks(void) {
    WmDrmProjectionHeadTest heads[1] = {
        { 1u, 0u, -50, 20, 1920u, 1080u, 1, 2000 },
    };
    int32_t bounds[4] = {0, 0, 0, 0};
    if (!wmwl_drm_projection_bounds(heads, 1u, bounds, 4u)) return 0;
    if (bounds[0] != -50 || bounds[1] != 20 || bounds[2] != 540 || bounds[3] != 960)
        return 0;
    if (wmwl_drm_output_enable_step(1u, 0u) != 2u) return 0;
    if (wmwl_drm_output_enable_step(1u, 1u) != 0u) return 0;
    if (wmwl_drm_modeset_precheck(1u, 2u, 0, 1u, 1u) != 2u) return 0;
    if (wmwl_drm_modeset_precheck(0u, 2u, 0, 0u, 1u) != 1u) return 0;
    if (wmwl_drm_render_step(1u, 1u, 1u, 1u, 1u, 0u) != 1u) return 0;
    if (wmwl_drm_render_step(1u, 1u, 1u, 1u, 1u, 1u) != 3u) return 0;
    if (wmwl_drm_submit_blocking(0u, 1u, 0u)) return 0;
    if (!wmwl_drm_submit_blocking(1u, 1u, 0u)) return 0;
    if (wmwl_drm_commit_plan(0u, 1u, 1u) != 22u) return 0;
    if (wmwl_drm_commit_plan(1u, 1u, 0u) != 33u) return 0;
    if (!wmwl_drm_reprobe_changed(0u, 1u, 2u)) return 0;
    if (!wmwl_drm_connector_usable(1u, 1u)) return 0;
    uint32_t flags[3] = { 1u, 0u, 1u };
    uint32_t order[3] = { 0u, 0u, 0u };
    if (wmwl_drm_desktop_first_order(flags, 3u, order, 3u) != 3u) return 0;
    if (order[0] != 1u || order[1] != 0u || order[2] != 2u) return 0;
    if (!wmwl_drm_card_seat_match(0u, (const uint8_t *)"", 0u,
                                  (const uint8_t *)"seat0", 5u)) return 0;
    if (!wmwl_drm_displaylink_driver((const uint8_t *)"evdi", 4u)) return 0;
    WmDrmModeInfo modes[2] = {
        { 1920u, 1080u, 60000u, 0u, 0u, 0u },
        { 1280u, 800u, 75000u, 1u, 1u, 0u },
    };
    if (wmwl_drm_pick_mode(modes, 2u, 0u, 0u, 0u, 0u, 0u, 0u) != 1) return 0;
    uint8_t name[32];
    memset(name, 0, sizeof name);
    if (wmwl_drm_multi_head_name((const uint8_t *)"card1", 5u,
            (const uint8_t *)"HDMI-A-1", 8u, name, sizeof name) != 14) return 0;
    if (strcmp((const char *)name, "card1-HDMI-A-1") != 0) return 0;
    if (!wmwl_drm_extra_plane_applies(0b10u, 1u)) return 0;
    if (wmwl_drm_clamp_axis(100.0, -2, 10) != 7.0) return 0;
    if (wmwl_tablet_bus((const uint8_t *)"usb", 3u) != 3u) return 0;
    return 1;
}
