/*
 * x11_host_tests.c - native X11 regression clients for the host policy hooks.
 *
 * Test-only translation unit (listed in package.blood c_sources next to the
 * other *_tests.c clients). Each hook returns 1 on success and 0 on failure;
 * backend/x11/x11_host_policy_tests.blood asserts the return value strictly.
 */

#define _POSIX_C_SOURCE 200809L
#include "../instantwm/x11_host.h"

#include <xcb/xcb.h>

#define REQUIRE(cond)                                                          \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "x11_host_tests:%d: %s failed\n", __LINE__, #cond);\
            return 0;                                                          \
        }                                                                      \
    } while (0)

typedef struct X11RenderColorTest {
    uint16_t red, green, blue, alpha;
} X11RenderColorTest;

typedef struct X11LidCacheTest {
    int32_t cached;
    uint64_t checked_ms;
} X11LidCacheTest;

extern X11RenderColorTest wm_x11_render_color(uint32_t argb);
extern WmOutput wm_x11_build_output(const uint8_t *name, size_t name_len,
    int32_t connected, int32_t has_crtc, int32_t x, int32_t y, int32_t w,
    int32_t h, uint32_t rotation, uint32_t refresh_milli, int32_t primary);
extern WmRandrOutput wm_x11_build_randr_output(const uint8_t *name,
    size_t name_len, uint32_t output, int32_t connected, uint32_t crtc,
    int32_t has_crtc, int32_t x, int32_t y, uint32_t w, uint32_t h,
    uint32_t mode, uint32_t rotation, uint32_t rotations,
    uint32_t refresh_milli);
extern int64_t wm_x11_free_crtc(const uint8_t *used, size_t used_len,
                                const uint32_t *crtcs, size_t crtcs_len);
extern int32_t wm_x11_lid_cache_prepare(X11LidCacheTest *cache, uint64_t now);
extern void wm_x11_lid_cache_store(X11LidCacheTest *cache, int32_t value);
extern int64_t wm_x11_keysym_offset(uint8_t code, uint8_t column,
                                    uint8_t min_keycode, uint8_t max_keycode,
                                    uint8_t per_code);
extern int32_t wm_x11_grab_lock_masks(uint16_t numlock_mask, uint16_t *out,
                                      size_t out_len);

// ---------------------------------------------------------------------------
// Window policy hook
// ---------------------------------------------------------------------------

int32_t wm_x11_test_window_policy(uint64_t handle) {
    REQUIRE(host_ready());
    WmScreen scr;
    REQUIRE(wm_screen(handle, &scr) == 1);
    REQUIRE(scr.root != 0u && scr.width > 0 && scr.height > 0);

    uint64_t win = wm_test_create_client_window(40, 30);
    REQUIRE(win != 0u);

    // Protocol clamp runs in Blood through wm_configure.
    REQUIRE(wm_configure(win, -99999, 99999, 0, -5, -3) == 1);
    WmGeometry g;
    REQUIRE(wm_get_geometry(win, &g) == 1);
    REQUIRE(g.x == -32768 && g.y == 32767);
    REQUIRE(g.w == 1 && g.h == 1 && g.border == 0);
    REQUIRE(wm_configure(win, 10, 20, 300, 40, 2) == 1);
    REQUIRE(wm_get_geometry(win, &g) == 1);
    REQUIRE(g.x == 10 && g.y == 20 && g.w == 300 && g.h == 40 && g.border == 2);

    // Map/unmap event-mask suppression restores both masks afterwards.
    const uint32_t root_mask = XCB_EVENT_MASK_PROPERTY_CHANGE |
                               XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
    const uint32_t client_mask = XCB_EVENT_MASK_PROPERTY_CHANGE |
                                 XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    REQUIRE(wm_select_input(win, client_mask) == 1);
    REQUIRE(wm_map_client(win, root_mask, client_mask) == 1);
    REQUIRE(wm_get_event_mask(win) == client_mask);
    REQUIRE(wm_get_event_mask((uint64_t)scr.root) == root_mask);
    WmWinAttrs attrs;
    REQUIRE(wm_get_window_attributes(win, &attrs) == 1);
    REQUIRE(attrs.mapped == 1u);
    REQUIRE(wm_unmap_client(win, root_mask, client_mask) == 1);
    REQUIRE(wm_get_event_mask(win) == client_mask);
    REQUIRE(wm_get_event_mask((uint64_t)scr.root) == root_mask);
    REQUIRE(wm_get_window_attributes(win, &attrs) == 1);
    REQUIRE(attrs.mapped == 0u);

    REQUIRE(wm_kill(win) == 1);
    REQUIRE(wm_get_geometry(win, &g) == 0);
    REQUIRE(wm_error_count(handle) == 0u);
    return 1;
}

// ---------------------------------------------------------------------------
// Event filter and resource ownership hook (independent X11 client)
// ---------------------------------------------------------------------------

static void x11_test_client_sync(xcb_connection_t *client) {
    free(xcb_get_input_focus_reply(client, xcb_get_input_focus(client), NULL));
    xcb_flush(client);
}

static int32_t x11_test_property_case(
    uint64_t handle, xcb_connection_t *client, uint32_t root,
    uint64_t target, const char *name, int expect_delivered) {
    uint64_t atom = wm_intern_atom(handle, (const uint8_t *)name, strlen(name));
    REQUIRE(atom != 0u);
    uint8_t value[1] = {0x5au};
    xcb_change_property(client, XCB_PROP_MODE_REPLACE, (xcb_window_t)target,
                        (xcb_atom_t)atom, XCB_ATOM_STRING, 8, 1, value);
    x11_test_client_sync(client);
    // Order the host queue behind the external client's request.
    WmGeometry g;
    REQUIRE(wm_get_geometry((uint64_t)root, &g) == 1);

    int found = 0;
    uint8_t mode = 0xffu;
    for (int i = 0; i < 32; i++) {
        WmEvent ev;
        if (wm_poll_event(handle, &ev) != 1) break;
        if (ev.kind == WM_EVENT_PROPERTY_NOTIFY && ev.win == target &&
            ev.atom == atom) {
            found = 1;
            mode = ev.mode;
            break;
        }
    }
    if (expect_delivered) {
        REQUIRE(found == 1);
        REQUIRE(mode == 0);
    } else {
        REQUIRE(found == 0);
    }
    return 1;
}

int32_t wm_x11_test_event_filter_client(uint64_t handle) {
    REQUIRE(host_ready());
    WmScreen scr;
    REQUIRE(wm_screen(handle, &scr) == 1);
    xcb_connection_t *client = xcb_connect(NULL, NULL);
    REQUIRE(client != NULL);
    REQUIRE(xcb_connection_has_error(client) == 0);

    xcb_window_t child = xcb_generate_id(client);
    xcb_create_window(client, XCB_COPY_FROM_PARENT, child, (xcb_window_t)scr.root,
                      0, 0, 10, 10, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                      XCB_COPY_FROM_PARENT, 0, NULL);
    x11_test_client_sync(client);
    REQUIRE(wm_select_input((uint64_t)child, XCB_EVENT_MASK_PROPERTY_CHANGE) == 1);
    REQUIRE(wm_select_input((uint64_t)scr.root, XCB_EVENT_MASK_PROPERTY_CHANGE) == 1);

    // Root mirrors are ignored on the root; client mirrors are ignored on any
    // window; client-owned properties remain delivered.
    REQUIRE(x11_test_property_case(handle, client, scr.root,
                                   (uint64_t)scr.root, "_NET_CLIENT_LIST", 0));
    REQUIRE(x11_test_property_case(handle, client, scr.root,
                                   (uint64_t)scr.root, "_NET_WORKAREA", 0));
    REQUIRE(x11_test_property_case(handle, client, scr.root,
                                   (uint64_t)scr.root, "WM_STATE", 0));
    REQUIRE(x11_test_property_case(handle, client, scr.root,
                                   (uint64_t)scr.root, "WM_NAME", 1));
    REQUIRE(x11_test_property_case(handle, client, scr.root, (uint64_t)child,
                                   "_NET_WM_DESKTOP", 0));
    REQUIRE(x11_test_property_case(handle, client, scr.root, (uint64_t)child,
                                   "_NET_CLIENT_INFO", 0));
    REQUIRE(x11_test_property_case(handle, client, scr.root, (uint64_t)child,
                                   "WM_STATE", 0));
    REQUIRE(x11_test_property_case(handle, client, scr.root, (uint64_t)child,
                                   "_NET_CLIENT_LIST", 1));
    REQUIRE(x11_test_property_case(handle, client, scr.root, (uint64_t)child,
                                   "WM_NAME", 1));
    REQUIRE(x11_test_property_case(handle, client, scr.root, (uint64_t)child,
                                   "WM_CLASS", 1));
    REQUIRE(x11_test_property_case(handle, client, scr.root, (uint64_t)child,
                                   "_NET_WM_NAME", 1));

    // WM-owned window: destroy without killing our connection.
    uint64_t own = wm_create_overlay_window(0, 0, 20, 20, 0u);
    REQUIRE(own != 0u);
    REQUIRE(wm_kill(own) == 1);
    WmGeometry g;
    REQUIRE(wm_get_geometry(own, &g) == 0);
    REQUIRE(wm_get_geometry((uint64_t)scr.root, &g) == 1);

    // External client window: XKillClient must remove it and leave the host.
    REQUIRE(wm_kill((uint64_t)child) == 1);
    REQUIRE(wm_get_geometry((uint64_t)child, &g) == 0);
    REQUIRE(wm_get_geometry((uint64_t)scr.root, &g) == 1);
    xcb_disconnect(client);
    REQUIRE(wm_error_count(handle) == 0u);
    return 1;
}

// ---------------------------------------------------------------------------
// Draw policy hook
// ---------------------------------------------------------------------------

int32_t wm_x11_test_draw_policy(uint64_t handle) {
    REQUIRE(host_ready());
    // Struct-return ABI of the Blood premultiply hook.
    X11RenderColorTest c = wm_x11_render_color(0x80123456u);
    REQUIRE(c.red == (uint16_t)((0x12u * 0x80u / 255u) * 0x101u));
    REQUIRE(c.green == (uint16_t)((0x34u * 0x80u / 255u) * 0x101u));
    REQUIRE(c.blue == (uint16_t)((0x56u * 0x80u / 255u) * 0x101u));
    REQUIRE(c.alpha == (uint16_t)(0x80u * 0x101u));

    uint64_t win = wm_create_overlay_window(0, 0, 64, 32, 0u);
    REQUIRE(win != 0u);
    int32_t fonts = wm_fonts_load((const uint8_t *)"DejaVu Sans Mono", 16u,
                                  140, (const uint8_t *)"DejaVu Sans", 11u, 160);
    REQUIRE(fonts > 0);
    REQUIRE(wm_font_height(0u) > 0);
    REQUIRE(wm_font_ascent(0u) > 0);
    REQUIRE(wm_draw_begin(win, 64, 32) == 1);
    REQUIRE(wm_draw_rect(0, 0, 64, 32, 0xFF102030u) == 1);
    REQUIRE(wm_draw_rect(2, 2, 4, 4, 0x80FFFFFFu) == 1);
    REQUIRE(wm_draw_rect(0, 0, 0, 4, 0xFF000000u) == 0);

    uint8_t rgba[64];
    for (size_t i = 0; i < sizeof rgba; i += 4u) {
        rgba[i] = 200u;
        rgba[i + 1u] = 30u;
        rgba[i + 2u] = 40u;
        rgba[i + 3u] = 255u;
    }
    REQUIRE(wm_draw_image(rgba, 64u, 2, 2, 4, 4) == 1);
    REQUIRE(wm_draw_image(rgba, 63u, 2, 2, 4, 4) == 0);
    REQUIRE(wm_draw_image(rgba, 64u, 61, 28, 4, 4) == 0);
    REQUIRE(wm_draw_image(rgba, 64u, -1, 0, 4, 4) == 0);
    REQUIRE(wm_draw_image(rgba, 64u, 0, 0, 0, 4) == 0);

    int32_t wA = wm_text_width((const uint8_t *)"A", 1u, 0u);
    int32_t wAB = wm_text_width((const uint8_t *)"AB", 2u, 0u);
    REQUIRE(wA > 1 && wAB > wA);
    REQUIRE(wm_draw_text(4, 20, (const uint8_t *)"AB", 2u, 0xFFFFFFFFu, 0u, 0) == wAB);
    REQUIRE(wm_draw_text(4, 20, (const uint8_t *)"AB", 2u, 0xFFFFFFFFu, 0u, wA) == wA);
    REQUIRE(wm_draw_text(4, 20, (const uint8_t *)"AB", 2u, 0xFFFFFFFFu, 0u, 1) == 0);
    REQUIRE(wm_draw_present(win) == 1);
    if (g_host.dpy != NULL) XSync(g_host.dpy, False);
    REQUIRE(wm_kill(win) == 1);
    REQUIRE(wm_error_count(handle) == 0u);
    return 1;
}

// ---------------------------------------------------------------------------
// RandR policy hook
// ---------------------------------------------------------------------------

int32_t wm_x11_test_randr_policy(uint64_t handle) {
    REQUIRE(host_ready());
    const char *long_name = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ABCD";
    WmOutput built = wm_x11_build_output((const uint8_t *)long_name,
                                          strlen(long_name), 1, 1, 11, 22, 333,
                                          444, 1u, 60000u, 1);
    REQUIRE(built.name[30] == (uint8_t)'4' && built.name[31] == 0);
    REQUIRE(built.connected == 1 && built.primary == 1 && built.active == 1);
    REQUIRE(built.x == 11 && built.y == 22 && built.w == 333 && built.h == 444);
    REQUIRE(built.rotation == 1u && built.refresh_milli == 60000u);

    WmOutput no_crtc = wm_x11_build_output((const uint8_t *)"DP-1", 4u, 1, 0,
                                           11, 22, 333, 444, 2u, 5u, 1);
    REQUIRE(no_crtc.connected == 1 && no_crtc.primary == 1);
    REQUIRE(no_crtc.x == 0 && no_crtc.y == 0 && no_crtc.w == 0 && no_crtc.h == 0);
    REQUIRE(no_crtc.active == 0 && no_crtc.rotation == 0u && no_crtc.refresh_milli == 0u);

    WmRandrOutput r0 = wm_x11_build_randr_output((const uint8_t *)"HDMI-1", 6u,
                                                  3u, 1, 7u, 0, 1, 2, 300u, 200u,
                                                  9u, 2u, 15u, 59999u);
    REQUIRE(r0.output == 3u && r0.crtc == 7u && r0.connected == 1);
    REQUIRE(r0.mode == 0u && r0.rotation == 1u && r0.active == 0);
    REQUIRE(r0.rotations == 0u && r0.refresh_milli == 0u);
    WmRandrOutput r1 = wm_x11_build_randr_output((const uint8_t *)"HDMI-1", 6u,
                                                  3u, 1, 7u, 1, -5, 15, 1920u, 1080u,
                                                  9u, 2u, 15u, 59999u);
    REQUIRE(r1.x == -5 && r1.y == 15 && r1.w == 1920u && r1.h == 1080u);
    REQUIRE(r1.mode == 9u && r1.rotation == 2u && r1.rotations == 15u);
    REQUIRE(r1.refresh_milli == 59999u && r1.active == 1);

    const uint8_t used[3] = {1u, 0u, 1u};
    const uint32_t crtcs[3] = {10u, 11u, 12u};
    REQUIRE(wm_x11_free_crtc(used, 3u, crtcs, 3u) == 1);
    const uint8_t all_used[3] = {1u, 1u, 1u};
    REQUIRE(wm_x11_free_crtc(all_used, 3u, crtcs, 3u) == -1);
    REQUIRE(wm_x11_free_crtc(used, 0u, crtcs, 3u) == -1);

    X11LidCacheTest cache = {-1, 0u};
    REQUIRE(sizeof(X11LidCacheTest) == 16u);
    REQUIRE(wm_x11_lid_cache_prepare(&cache, 100u) == 0);
    wm_x11_lid_cache_store(&cache, 1);
    REQUIRE(cache.cached == 1 && cache.checked_ms == 100u);
    REQUIRE(wm_x11_lid_cache_prepare(&cache, 599u) == 1);
    REQUIRE(cache.cached == 1);
    REQUIRE(wm_x11_lid_cache_prepare(&cache, 600u) == 0);
    REQUIRE(cache.checked_ms == 600u);
    wm_x11_lid_cache_store(&cache, -1);
    REQUIRE(wm_x11_lid_cache_prepare(&cache, 600u) == 1);
    REQUIRE(cache.cached == -1);
    REQUIRE(wm_x11_lid_cache_prepare(&cache, 50u) == 0);
    REQUIRE(cache.checked_ms == 50u);

    WmOutput outs[16];
    memset(outs, 0, sizeof outs);
    uint32_t total = wm_outputs(handle, outs, 16u);
    REQUIRE(total > 0u && total <= 16u);
    int has_nul = 0;
    for (int i = 0; i < 32; i++) if (outs[0].name[i] == 0) has_nul = 1;
    REQUIRE(has_nul);
    REQUIRE(outs[0].connected == 1 && outs[0].active == 1);
    REQUIRE(outs[0].w > 0 && outs[0].h > 0);

    WmRandrOutput routs[16];
    memset(routs, 0, sizeof routs);
    uint32_t rtotal = wm_randr_outputs(handle, routs, 16u);
    REQUIRE(rtotal > 0u && rtotal <= 16u);
    REQUIRE(routs[0].output != 0u && routs[0].crtc != XCB_NONE);
    REQUIRE(routs[0].mode != 0u && routs[0].rotation != 0u);
    REQUIRE(routs[0].active == 1 && routs[0].w > 0u && routs[0].h > 0u);
    WmModeInfo modes[64];
    uint32_t mtotal = wm_output_modes(handle, routs[0].output, modes, 64u);
    REQUIRE(mtotal > 0u);
    REQUIRE(modes[0].id != 0u && modes[0].w > 0u && modes[0].h > 0u);
    REQUIRE(wm_error_count(handle) == 0u);
    return 1;
}

// ---------------------------------------------------------------------------
// Input policy hook
// ---------------------------------------------------------------------------

int32_t wm_x11_test_input_policy(uint64_t handle) {
    REQUIRE(host_ready());
    REQUIRE(wm_x11_keysym_offset(8u, 0u, 8u, 20u, 4u) == 0);
    REQUIRE(wm_x11_keysym_offset(9u, 2u, 8u, 20u, 4u) == 6);
    REQUIRE(wm_x11_keysym_offset(7u, 0u, 8u, 20u, 4u) == -1);
    REQUIRE(wm_x11_keysym_offset(8u, 4u, 8u, 20u, 4u) == -1);

    uint16_t locks[4] = {0xffffu, 0xffffu, 0xffffu, 0xffffu};
    REQUIRE(wm_x11_grab_lock_masks(0u, locks, 4u) == 2);
    REQUIRE(locks[0] == 0u && locks[1] == 2u); // MOD_CAPS
    REQUIRE(wm_x11_grab_lock_masks(4u, locks, 4u) == 4);
    REQUIRE(locks[0] == 0u && locks[1] == 2u && locks[2] == 4u && locks[3] == 6u);

    WmScreen scr;
    REQUIRE(wm_screen(handle, &scr) == 1);
    REQUIRE(wm_grab_buttons((uint64_t)scr.root, 0x40u, 0u) == 1);
    REQUIRE(wm_ungrab_buttons((uint64_t)scr.root) == 1);

    const uint32_t shapes[14] = {
        34u, 52u, 60u, 116u, 108u, 138u, 16u, 96u, 70u, 134u, 136u, 14u, 12u, 999u,
    };
    for (size_t i = 0; i < 14u; i++) {
        uint32_t shape = shapes[i];
        REQUIRE(wm_set_cursor(shape) == 1);
        uint32_t cursor = wm_test_last_root_cursor();
        REQUIRE(cursor != 0u);
        REQUIRE(wm_set_cursor(shape) == 1);
        REQUIRE(wm_test_last_root_cursor() == cursor);
        REQUIRE(wm_grab_pointer((uint64_t)scr.root, shape) == 1);
        REQUIRE(wm_test_last_grab_cursor() == cursor);
        REQUIRE(wm_ungrab_pointer() == 1);
    }
    REQUIRE(wm_error_count(handle) == 0u);
    return 1;
}

// ---------------------------------------------------------------------------
// Tray bridge hook
// ---------------------------------------------------------------------------

int32_t wm_x11_test_tray_bridge(uint64_t handle) {
    REQUIRE(host_ready());
    WmScreen scr;
    REQUIRE(wm_screen(handle, &scr) == 1);
    REQUIRE(wm_tray_configure(0, 0) == 0);
    REQUIRE(wm_tray_configure(1, 4) == 1);
    uint64_t selection = wm_intern_atom(handle,
        (const uint8_t *)"_NET_SYSTEM_TRAY_S0", 20u);
    REQUIRE(selection != 0u);
    uint64_t manager = wm_get_selection_owner(selection);
    REQUIRE(manager != 0u);

    uint64_t bar1 = wm_create_bar_window(0, 30, 400, 24, 0x00203040u);
    REQUIRE(bar1 != 0u);
    REQUIRE(wm_map(bar1) == 1);
    WmGeometry mg;
    REQUIRE(wm_get_geometry(manager, &mg) == 1);
    REQUIRE(mg.x + mg.w == 400 && mg.y == 30 && mg.h == 24);

    // Unpinned: a higher (smaller y) bar becomes active once mapped.
    uint64_t bar2 = wm_create_bar_window(400, 0, 400, 24, 0x00203040u);
    REQUIRE(bar2 != 0u);
    REQUIRE(wm_map(bar2) == 1);
    REQUIRE(wm_get_geometry(manager, &mg) == 1);
    REQUIRE(mg.x + mg.w == 800 && mg.y == 0 && mg.h == 24);

    // Pinned target wins over geometry, and configure follows the active bar.
    REQUIRE(wm_tray_set_bar((uint32_t)bar1) == 1);
    REQUIRE(wm_get_geometry(manager, &mg) == 1);
    REQUIRE(mg.x + mg.w == 400 && mg.y == 30);
    REQUIRE(wm_configure(bar1, 10, 50, 420, 26, 0) == 1);
    REQUIRE(wm_get_geometry(manager, &mg) == 1);
    REQUIRE(mg.x + mg.w == 430 && mg.y == 50 && mg.h == 26);

    // Unmapping the active bar hides the manager; remapping restores it.
    REQUIRE(wm_unmap(bar1) == 1);
    WmWinAttrs attrs;
    REQUIRE(wm_get_window_attributes(manager, &attrs) == 1);
    REQUIRE(attrs.mapped == 0u);
    REQUIRE(wm_map(bar1) == 1);
    REQUIRE(wm_get_window_attributes(manager, &attrs) == 1);
    REQUIRE(attrs.mapped == 1u);
    REQUIRE(wm_get_geometry(manager, &mg) == 1);
    REQUIRE(mg.x + mg.w == 430 && mg.y == 50 && mg.h == 26);

    REQUIRE(wm_tray_width() == 0);
    REQUIRE(wm_tray_configure(0, 4) == 0);
    REQUIRE(wm_get_window_attributes(manager, &attrs) == 1);
    REQUIRE(attrs.mapped == 0u);
    REQUIRE(wm_tray_width() == 0);
    REQUIRE(wm_get_selection_owner(selection) == manager);
    REQUIRE(wm_kill(bar1) == 1);
    REQUIRE(wm_kill(bar2) == 1);
    REQUIRE(wm_set_selection_owner(0u, selection) == 1);
    REQUIRE(wm_error_count(handle) == 0u);
    (void)scr;
    return 1;
}
