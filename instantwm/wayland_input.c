/*
 * wayland_input.c - xkb keymap/state, seat, focus routing, keyboard/pointer/touch event senders.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"
#include "host_text_util.h"

/* Focus precedence is shared with backend/input_target.blood. */
extern uint32_t wmwl_input_keyboard_target(uint32_t locked, uint32_t lock_id,
                                           uint32_t popup_active, uint32_t popup_id,
                                           uint32_t layer_id, uint32_t xwl_id,
                                           uint32_t focused_id);

extern uint64_t wmwl_surface_role_cursor(uint32_t role, uint32_t associated);
extern void wmwl_render_surface_size(int32_t bw, int32_t bh, int32_t transform,
                                     int32_t scale, uint32_t solid, int32_t sw,
                                     int32_t sh, uint32_t vp_dst_set, int32_t vp_dst_w,
                                     int32_t vp_dst_h, WmwlRenderSize *out);
#define SURFACE_ROLE_OK 0u
#define SURFACE_CURSOR_HAS_XDG_SURFACE 1u
#define SURFACE_CURSOR_HAS_LAYER_SURFACE 2u
#define SURFACE_CURSOR_HAS_SUBSURFACE 4u
#define SURFACE_CURSOR_HAS_INPUT_POPUP 8u
#define SURFACE_CURSOR_HAS_XDG_TOPLEVEL 16u
#define SURFACE_CURSOR_HAS_XDG_POPUP 32u

/* Shared input-host policy exports (backend/input_host_policy.blood). */
extern uint32_t wmwl_seat_capabilities(uint32_t touch_available);
extern uint32_t wmwl_seat_bind_sends_name(uint32_t version);
extern uint32_t wmwl_input_pointer_route(uint32_t locked, uint32_t popup_active,
                                         uint32_t over_border);
extern uint32_t wmwl_seat_repeat_info_supported(uint32_t version);
extern uint32_t wmwl_pointer_frame_supported(uint32_t version);
extern uint32_t wmwl_border_button_claim_press(uint32_t locked, uint32_t popup_active,
                                               uint32_t drag_active, uint32_t over_border);
extern uint64_t wmwl_claimed_button_add(uint32_t *buttons, size_t buttons_len,
                                        uint32_t count, uint32_t button);
extern uint64_t wmwl_claimed_button_take(uint32_t *buttons, size_t buttons_len,
                                         uint32_t count, uint32_t button);
extern uint32_t wmwl_layer_focus_reconcile(uint32_t cur_live, uint32_t cur_exclusive,
                                           uint32_t cur_layer, uint32_t cur_id,
                                           uint32_t auto_present, uint32_t auto_layer,
                                           uint32_t auto_id);
extern uint32_t wmwl_layer_user_request_allowed(uint32_t locked, uint32_t surface_live,
                                                uint32_t layer, uint32_t interactivity,
                                                uint32_t auto_present, uint32_t auto_layer);
extern uint32_t wmwl_layer_exclusive_owns(uint32_t cur_live, uint32_t interactivity);
extern uint64_t wmwl_cursor_logical_size(uint32_t valid_input, uint32_t vp_dst_set,
                                         int32_t vp_dst_w, int32_t vp_dst_h,
                                         int32_t transform, int32_t buf_w, int32_t buf_h,
                                         int32_t scale);
extern int32_t wmwl_cursor_clamp_hotspot(int32_t hotspot, int32_t logical_extent);
extern uint32_t wmwl_cursor_serial_ok(uint32_t has_enter, uint32_t serial_matches);
extern uint32_t wmwl_client_cursor_presentation(uint32_t wm_cursor_active, uint32_t mode,
                                                uint32_t client_present, uint32_t client_focused,
                                                uint32_t surface_live, uint32_t surface_same_client);
typedef struct CursorSetPlan {
    uint32_t action, next_mode, clear_surface, set_listener;
    uint32_t reset_hot, set_hot, reset_commit_gen, notify;
} CursorSetPlan;
_Static_assert(sizeof(CursorSetPlan) == 32, "CursorSetPlan layout");
extern void wmwl_cursor_set_plan(uint32_t focused, uint32_t request_hide,
                                 uint32_t current_mode, uint32_t current_client_present,
                                 uint32_t current_client_same, uint32_t current_surface_present,
                                 uint32_t current_surface_same, CursorSetPlan *out);
extern uint32_t wmwl_cursor_surface_destroy_resets(uint32_t mode);
extern uint32_t wmwl_cursor_pointer_destroy_resets(uint32_t mode, uint32_t client_matches,
                                                   uint32_t still_has_pointer);
extern uint32_t wmwl_cursor_app_shape_visible(uint32_t wm_cursor_active);
extern uint32_t wmwl_key_code_trackable(uint32_t code);
extern uint32_t wmwl_key_same_target(uint32_t target_live, uint32_t target_id,
                                     uint32_t pending_target, uint32_t state,
                                     uint32_t stored_target);
extern uint64_t wmwl_shortcut_repeat_plan(uint32_t has_timer, uint32_t code,
                                          uint32_t shortcut_code, uint32_t pressed,
                                          uint32_t serial_matches, int32_t repeat_rate,
                                          uint32_t keysym, uint32_t consumed,
                                          uint32_t prior_state, int32_t repeat_delay);
extern uint32_t wmwl_xkb_mod2_active(uint32_t mod2_active, uint32_t numlock_active);

#define INPUT_CURSOR_MODE_NONE 0u
#define INPUT_CURSOR_MODE_SURFACE 1u
#define INPUT_CURSOR_MODE_HIDDEN 2u
#define INPUT_CURSOR_ACT_IGNORE 0u
#define INPUT_CURSOR_ACT_HIDE 1u
#define INPUT_CURSOR_ACT_SURFACE 2u
#define INPUT_SHORTCUT_REPEAT_NONE 0u
#define INPUT_SHORTCUT_REPEAT_CANCEL 1u
#define INPUT_SHORTCUT_REPEAT_ARM 2u
#define INPUT_POINTER_ROUTE_LOCK 0u
#define INPUT_POINTER_ROUTE_POPUP 1u
#define INPUT_POINTER_ROUTE_NONE 2u
#define INPUT_POINTER_ROUTE_SURFACE 3u

/* ------------------------------------------------------------------------- */
/* xkb: keymap, state, modifier translation                                    */
/* ------------------------------------------------------------------------- */

/* Blood-callable modifier table hook (wayland.blood x11_mods_mask). The host
 * reports the eight raw modifier booleans; callers keep this C fallback when
 * no hook is installed yet. */
WmwlModsMaskFn g_wmwl_mods_mask = NULL;

void wmwl_set_mod_hooks(WmwlModsMaskFn mods) {
    g_wmwl_mods_mask = mods;
}

static uint16_t x11_mods_mask_ref(uint32_t shift, uint32_t caps, uint32_t ctrl,
                                  uint32_t mod1, uint32_t mod2, uint32_t mod3,
                                  uint32_t mod4, uint32_t mod5) {
    uint16_t m = 0;
    if (shift != 0u) m |= 1u;
    if (caps != 0u) m |= 2u;
    if (ctrl != 0u) m |= 4u;
    if (mod1 != 0u) m |= 8u;
    if (mod2 != 0u) m |= 16u;
    if (mod3 != 0u) m |= 32u;
    if (mod4 != 0u) m |= 64u;
    if (mod5 != 0u) m |= 128u;
    return m;
}

static uint16_t x11_mods_decide(uint32_t shift, uint32_t caps, uint32_t ctrl,
                                uint32_t mod1, uint32_t mod2, uint32_t mod3,
                                uint32_t mod4, uint32_t mod5) {
    if (g_wmwl_mods_mask != NULL) {
        return (uint16_t)(g_wmwl_mods_mask(shift, caps, ctrl, mod1, mod2,
                                           mod3, mod4, mod5) & 0xFFFFu);
    }
    return x11_mods_mask_ref(shift, caps, ctrl, mod1, mod2, mod3, mod4, mod5);
}

uint16_t x11_mods_of(struct xkb_state *st) {
    if (st == NULL) return 0;
    uint32_t shift = xkb_state_mod_name_is_active(st, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0 ? 1u : 0u;
    uint32_t caps = xkb_state_mod_name_is_active(st, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_EFFECTIVE) > 0 ? 1u : 0u;
    uint32_t ctrl = xkb_state_mod_name_is_active(st, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0 ? 1u : 0u;
    uint32_t mod1 = xkb_state_mod_name_is_active(st, "Mod1", XKB_STATE_MODS_EFFECTIVE) > 0 ? 1u : 0u;
    /* NumLock usually lives on Mod2; the wayland backend reports numlock_mask
     * 0, so strip it here instead (documented, shared in input_host_policy). */
    uint32_t mod2_raw = xkb_state_mod_name_is_active(st, "Mod2", XKB_STATE_MODS_EFFECTIVE) > 0 ? 1u : 0u;
    uint32_t numlock = xkb_state_mod_name_is_active(st, XKB_MOD_NAME_NUM, XKB_STATE_MODS_EFFECTIVE) > 0 ? 1u : 0u;
    uint32_t mod2 = wmwl_xkb_mod2_active(mod2_raw, numlock);
    uint32_t mod3 = xkb_state_mod_name_is_active(st, "Mod3", XKB_STATE_MODS_EFFECTIVE) > 0 ? 1u : 0u;
    uint32_t mod4 = xkb_state_mod_name_is_active(st, "Mod4", XKB_STATE_MODS_EFFECTIVE) > 0 ? 1u : 0u;
    uint32_t mod5 = xkb_state_mod_name_is_active(st, "Mod5", XKB_STATE_MODS_EFFECTIVE) > 0 ? 1u : 0u;
    return x11_mods_decide(shift, caps, ctrl, mod1, mod2, mod3, mod4, mod5);
}

/* Native-test entries: flags bit i is the i-th raw modifier boolean
 * (shift, caps, ctrl, mod1, mod2, mod3, mod4, mod5); the live entry goes
 * through the Blood callback when installed, the fallback is the C table. */
uint32_t wmwl_test_mods_mask(uint32_t flags) {
    return (uint32_t)x11_mods_decide(flags & 1u, (flags >> 1) & 1u, (flags >> 2) & 1u,
                                     (flags >> 3) & 1u, (flags >> 4) & 1u,
                                     (flags >> 5) & 1u, (flags >> 6) & 1u,
                                     (flags >> 7) & 1u);
}

uint32_t wmwl_test_mods_mask_fallback(uint32_t flags) {
    return (uint32_t)x11_mods_mask_ref(flags & 1u, (flags >> 1) & 1u, (flags >> 2) & 1u,
                                       (flags >> 3) & 1u, (flags >> 4) & 1u,
                                       (flags >> 5) & 1u, (flags >> 6) & 1u,
                                       (flags >> 7) & 1u);
}

static void keymap_refresh_string(WmwlHost *h) {
    free(h->keymap_str);
    h->keymap_str = NULL;
    h->keymap_size = 0;
    if (h->xkb_keymap == NULL) return;
    char *s = xkb_keymap_get_as_string(h->xkb_keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (s == NULL) return;
    h->keymap_str = s;
    h->keymap_size = strlen(s) + 1;
}

void keymap_set(WmwlHost *h, struct xkb_keymap *km) {
    if (km == NULL) return;
    struct xkb_state *st = xkb_state_new(km);
    if (st == NULL) {
        xkb_keymap_unref(km);
        return;
    }
    if (h->xkb_state != NULL) xkb_state_unref(h->xkb_state);
    if (h->xkb_keymap != NULL) xkb_keymap_unref(h->xkb_keymap);
    h->xkb_keymap = km;
    h->xkb_state = st;
    keymap_refresh_string(h);
}

void xkb_init_default(WmwlHost *h) {
    h->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (h->xkb_ctx == NULL) return;
    struct xkb_rule_names names;
    memset(&names, 0, sizeof names);
    names.rules = "evdev";
    names.model = "pc105";
    names.layout = getenv("XKB_DEFAULT_LAYOUT");
    names.variant = getenv("XKB_DEFAULT_VARIANT");
    names.options = getenv("XKB_DEFAULT_OPTIONS");
    struct xkb_keymap *km = xkb_keymap_new_from_names(h->xkb_ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (km != NULL) keymap_set(h, km);
}

/* Apply a configured XKB layout to the host seat keymap (Rust
 * WaylandState::set_keyboard_layout). Rebuilds the keymap from the rule
 * names, installs it for WM keysym translation and re-sends wl_keyboard.keymap
 * to every existing keyboard client (and the input-method grab). An invalid
 * layout fails before touching the active keymap. */
int32_t wmwl_set_keyboard_layout(uint64_t handle,
                                 const uint8_t *rules, size_t rules_len,
                                 const uint8_t *layout, size_t layout_len,
                                 const uint8_t *variant, size_t variant_len,
                                 const uint8_t *options, size_t options_len,
                                 const uint8_t *model, size_t model_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->xkb_ctx == NULL) return 0;
    char rules_buf[64], layout_buf[64], variant_buf[64], model_buf[64];
    char options_buf[512];
    const char *r = cstr_arg(rules, rules_len, rules_buf, sizeof rules_buf);
    const char *l = cstr_arg(layout, layout_len, layout_buf, sizeof layout_buf);
    const char *v = cstr_arg(variant, variant_len, variant_buf, sizeof variant_buf);
    const char *o = cstr_arg(options, options_len, options_buf, sizeof options_buf);
    const char *m = cstr_arg(model, model_len, model_buf, sizeof model_buf);
    if (l == NULL || l[0] == 0) return 0;
    struct xkb_rule_names names;
    memset(&names, 0, sizeof names);
    names.rules = (r != NULL && r[0] != 0) ? r : "evdev";
    names.model = (m != NULL) ? m : "";
    names.layout = l;
    names.variant = (v != NULL) ? v : "";
    names.options = (o != NULL && o[0] != 0) ? o : NULL;
    struct xkb_keymap *km = xkb_keymap_new_from_names(
        h->xkb_ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (km == NULL) return 0;
    keymap_set(h, km);
    if (h->keymap_str == NULL || h->keymap_size == 0) return 0;
    WmwlKbd *k;
    wl_list_for_each(k, &h->keyboard_resources, link) send_keymap_to(h, k->resource);
    im_keyboard_grab_keymap(h);
    h->mods_depressed = 0;
    h->mods_latched = 0;
    h->mods_locked = 0;
    h->mods_group = 0;
    modifiers_send(h);
    h->xkb_layout_configured = 1;
    return 1;
}

/* Level-0 keysym for a keycode in the active layout, ignoring Shift/Caps.
 * The WM matches bindings against the unshifted base symbol plus an X11
 * modifier mask (Rust Keysym::raw_syms().first()): Shift+2 must arrive as
 * keysym 2 with MOD_SHIFT so Super+Shift+2 binds SetClientTag, not '@'. */
xkb_keysym_t xkb_raw_keysym(WmwlHost *h, xkb_keycode_t kc) {
    if (h == NULL || h->xkb_keymap == NULL || h->xkb_state == NULL) return XKB_KEY_NoSymbol;
    xkb_layout_index_t layout = xkb_state_key_get_layout(h->xkb_state, kc);
    if (layout == XKB_LAYOUT_INVALID) layout = 0;
    const xkb_keysym_t *syms = NULL;
    int n = xkb_keymap_key_get_syms_by_level(h->xkb_keymap, kc, layout, 0, &syms);
    if (n <= 0 || syms == NULL) return XKB_KEY_NoSymbol;
    return syms[0];
}

/* ------------------------------------------------------------------------- */
/* Sending protocol state to clients                                          */
/* ------------------------------------------------------------------------- */

void send_keymap_to(WmwlHost *h, struct wl_resource *kbd) {
    if (h->keymap_str == NULL || h->keymap_size == 0) return;
    size_t size = h->keymap_size;
    int fd = memfd_create("instantwm-keymap", MFD_CLOEXEC);
    if (fd < 0) return;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return; }
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { close(fd); return; }
    memcpy(p, h->keymap_str, size);
    munmap(p, size);
    wl_keyboard_send_keymap(kbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)size);
    close(fd);
}

/* Effective keyboard focus: the session lock surface while locked, the grab
 * popup while a popup grab is active, an interactive layer-shell menu while
 * one owns the keyboard, else the WM's focused window. */
WmwlSurface *input_keyboard_target(WmwlHost *h) {
    uint32_t layer_id = 0u;
    if (h->layer_kbd_id != 0) {
        WmwlSurface *ls = surface_by_id(h, h->layer_kbd_id);
        if (ls != NULL && ls->layer_mapped) layer_id = ls->id;
    }
    uint32_t xwl_id = 0u;
    if (h->xwl_kbd_id != 0) {
        WmwlSurface *xs = surface_by_id(h, h->xwl_kbd_id);
        if (xs != NULL) xwl_id = xs->id;
    }
    uint32_t lock_id = h->lock_focus != NULL ? h->lock_focus->id : 0u;
    uint32_t popup_id = h->popup_grab != NULL ? h->popup_grab->id : 0u;
    uint32_t focused_id = h->focused != NULL ? h->focused->id : 0u;
    uint32_t chosen = wmwl_input_keyboard_target(
        h->session_lock != NULL ? 1u : 0u, lock_id,
        h->popup_grab != NULL ? 1u : 0u, popup_id,
        layer_id, xwl_id, focused_id);
    if (chosen == 0u) return NULL;
    if (chosen == lock_id && h->lock_focus != NULL) return h->lock_focus;
    if (chosen == popup_id && h->popup_grab != NULL) return h->popup_grab;
    if (chosen == layer_id && layer_id != 0u) return surface_by_id(h, chosen);
    if (chosen == xwl_id && xwl_id != 0u) return surface_by_id(h, chosen);
    if (chosen == focused_id && h->focused != NULL) return h->focused;
    return surface_by_id(h, chosen);
}

/* ------------------------------------------------------------------------- */
/* Layer-shell keyboard focus                                                 */
/* ------------------------------------------------------------------------- */
/*
 * wlr-layer-shell keyboard interactivity is a focus policy, not a request:
 *   none (0)       never takes the keyboard
 *   exclusive (1)  an upper-layer (Top/Overlay) surface takes it automatically
 *                  when mapped; a lower one only on user interaction
 *   on-demand (2)  takes it only when the user clicks it
 * This mirrors the Rust original's LayerKeyboardPolicy (compositor/
 * layer_shell/keyboard.rs): upper exclusive layers hold the seat until they
 * unmap, and WM selection changes never steal it back. The pure decision also
 * exists in Blood (layer_focus_policy in wayland.blood); the native test
 * compares both over the whole input grid so they cannot drift.
 */

enum {
    WM_LAYER_KB_NONE = 0,
    WM_LAYER_KB_EXCLUSIVE = 1,
    WM_LAYER_KB_ON_DEMAND = 2,
};

enum {
    WM_LAYER_FOCUS_NONE = 0,
    WM_LAYER_FOCUS_AUTO = 1,
    WM_LAYER_FOCUS_USER = 2,
};

int layer_focus_policy(uint32_t layer, uint32_t interactivity, int mapped, int user_request) {
    if (!mapped || interactivity == WM_LAYER_KB_NONE) return WM_LAYER_FOCUS_NONE;
    if (user_request) return WM_LAYER_FOCUS_USER;
    /* wlr layer order: 0 background, 1 bottom, 2 top, 3 overlay. */
    if (interactivity == WM_LAYER_KB_EXCLUSIVE && layer >= 2u) return WM_LAYER_FOCUS_AUTO;
    return WM_LAYER_FOCUS_NONE;
}

/* Is `id` a live layer surface with an interactive keyboard policy? */
static WmwlSurface *layer_kbd_surface(WmwlHost *h, uint32_t id) {
    WmwlSurface *s = surface_by_id(h, id);
    if (s == NULL || s->role != WM_ROLE_LAYER || !s->layer_mapped) return NULL;
    return s;
}

/* Topmost mapped surface that takes focus automatically: Overlay beats Top,
 * and within one layer the last drawn entry is on top. */
static WmwlSurface *layer_topmost_exclusive(WmwlHost *h) {
    WmwlSurface *best = NULL;
    for (int l = 2; l <= 3; l++) {
        WmwlSurface *s;
        wl_list_for_each(s, &h->layers[l], link_layer) {
            if (layer_focus_policy((uint32_t)l, s->kb_interactivity, 1, 0) == WM_LAYER_FOCUS_AUTO)
                best = s;
        }
    }
    return best;
}

/* Re-derive layer keyboard ownership from the current layer state. Runs once
 * per event-loop tick (host_pump_events) because a layer maps on buffer
 * commit, which no hook of this module owns. */
void layer_focus_reconcile(WmwlHost *h) {
    /* Cursor surface commits have no hook of their own: observe the commit
     * generation once per tick (also while a session lock is active) so
     * texture invalidation, redraw and image-capture cursor changes follow. */
    cursor_surface_sync(h, 1);
    surface_sync_origins(h);
    if (h->session_lock != NULL && h->session_lock->active) return;
    /* Layer arrangement (size configures, placement) runs on the same tick:
     * a layer maps or resizes on buffer commit, which has no hook here. */
    layer_arrange(h);
    WmwlSurface *cur = layer_kbd_surface(h, h->layer_kbd_id);
    WmwlSurface *auto_s = layer_topmost_exclusive(h);
    h->layer_kbd_id = wmwl_layer_focus_reconcile(
        cur != NULL ? 1u : 0u,
        cur != NULL && cur->kb_interactivity == WM_LAYER_KB_EXCLUSIVE ? 1u : 0u,
        cur != NULL ? cur->layer : 0u,
        cur != NULL ? cur->id : 0u,
        auto_s != NULL ? 1u : 0u,
        auto_s != NULL ? auto_s->layer : 0u,
        auto_s != NULL ? auto_s->id : 0u);
    keyboard_focus_update(h);
    /* A surface that appeared under a stationary cursor must still get
     * wl_pointer.enter: menus map from a click, no motion follows. */
    pointer_focus_update(h, 0);
}

/* A pointer press over an interactive layer surface focuses it (on-demand). */
void layer_focus_user_request(WmwlHost *h, WmwlSurface *s) {
    if (s == NULL) return;
    int surface_live = layer_kbd_surface(h, s->id) != NULL;
    WmwlSurface *auto_s = layer_topmost_exclusive(h);
    if (wmwl_layer_user_request_allowed(
            h->session_lock != NULL ? 1u : 0u,
            surface_live ? 1u : 0u, s->layer, s->kb_interactivity,
            auto_s != NULL ? 1u : 0u, auto_s != NULL ? auto_s->layer : 0u) == 0u)
        return;
    h->layer_kbd_id = s->id;
    keyboard_focus_update(h);
}

/* Whether an exclusive layer surface currently owns the keyboard (WM
 * shortcuts are withheld then, like the Rust original's ShortcutSuppression). */
int layer_exclusive_focused(WmwlHost *h) {
    WmwlSurface *s = layer_kbd_surface(h, h->layer_kbd_id);
    return wmwl_layer_exclusive_owns(
        s != NULL ? 1u : 0u, s != NULL ? s->kb_interactivity : 0u) != 0u;
}


static int claimed_button_add(WmwlHost *h, uint32_t button) {
    uint64_t result = wmwl_claimed_button_add(
        h->wm_claimed_buttons, 8u, h->wm_claimed_button_count, button);
    h->wm_claimed_button_count = (uint32_t)result;
    return (int)(result >> 32u);
}

static int claimed_button_take(WmwlHost *h, uint32_t button) {
    uint64_t result = wmwl_claimed_button_take(
        h->wm_claimed_buttons, 8u, h->wm_claimed_button_count, button);
    h->wm_claimed_button_count = (uint32_t)result;
    return (int)(result >> 32u);
}

/* Effective pointer focus, same redirection plus hit testing normally. */
static WmwlSurface *input_pointer_target(WmwlHost *h) {
    int over_border = 0;
    if (h->session_lock == NULL && h->popup_grab == NULL) {
        /* A topmost visible border ring is a WM handle: do not focus the client
         * surface underneath it. */
        over_border = wmwl_border_ring_surface_at(
            h, (int32_t)h->pointer_x, (int32_t)h->pointer_y) != NULL;
    }
    uint32_t route = wmwl_input_pointer_route(
        h->session_lock != NULL ? 1u : 0u,
        h->popup_grab != NULL ? 1u : 0u,
        over_border != 0 ? 1u : 0u);
    if (route == INPUT_POINTER_ROUTE_LOCK) return h->lock_focus;
    if (route == INPUT_POINTER_ROUTE_POPUP) return h->popup_grab;
    if (route == INPUT_POINTER_ROUTE_NONE) return NULL;
    return surface_at(h, (int32_t)h->pointer_x, (int32_t)h->pointer_y);
}

/* Send wl_keyboard/wl_pointer leave exactly once for a surface whose
 * wl_resource is about to be destroyed. The resource is still valid here;
 * clearing each device's focused pointer first means the focus updates that
 * run later in the destroy path cannot marshal leave with a NULL surface. */
void surface_focus_leave(WmwlHost *h, WmwlSurface *s) {
    if (s->resource == NULL) return;
    touch_surface_gone(h, s);
    text_input_surface_gone(h, s);
    tablet_surface_gone(h, s);
    uint32_t serial = wl_display_next_serial(h->display);
    WmwlKbd *k;
    wl_list_for_each(k, &h->keyboard_resources, link) {
        if (k->focused != s) continue;
        wl_keyboard_send_leave(k->resource, serial, s->resource);
        k->focused = NULL;
    }
    WmwlPtr *p;
    wl_list_for_each(p, &h->pointer_resources, link) {
        if (p->focused != s) continue;
        wl_pointer_send_leave(p->resource, serial, s->resource);
        p->focused = NULL;
    }
}

/* Keyboard enter/leave for every keyboard resource, based on the effective
 * focus. */
void keyboard_focus_update(WmwlHost *h) {
    WmwlKbd *k;
    WmwlSurface *target = input_keyboard_target(h);
    selection_focus_update(h);
    if (h->session_lock != NULL && h->session_lock->active) touch_lock_reset(h);
    wl_list_for_each(k, &h->keyboard_resources, link) {
        struct wl_client *cl = wl_resource_get_client(k->resource);
        WmwlSurface *want = NULL;
        if (target != NULL && surface_client(target) == cl) want = target;
        if (k->focused == want) continue;
        uint32_t serial = wl_display_next_serial(h->display);
        NESTED_DEBUG("kbd focus %p -> %p (surface id=%u)\n", (void *)k->focused, (void *)want, want != NULL ? (unsigned)want->id : 0u);
        if (k->focused != NULL && k->focused->resource != NULL) {
            wl_keyboard_send_leave(k->resource, serial, k->focused->resource);
        } else if (k->focused != NULL) {
            h->leave_null_attempts++;
        }
        if (want != NULL) {
            struct wl_array keys;
            wl_array_init(&keys);
            wl_keyboard_send_enter(k->resource, serial, want->resource, &keys);
            wl_array_release(&keys);
        }
        k->focused = want;
    }
    text_input_focus_update(h, target);
}

/* Pointer enter/leave/motion per pointer resource. Lock surfaces and grab
 * popups take pointer focus regardless of what is under the cursor. */
void pointer_focus_update(WmwlHost *h, int motion) {
    WmwlPtr *p;
    WmwlSurface *target = input_pointer_target(h);
    int cursor_before = client_cursor_presentation(h);
    wl_list_for_each(p, &h->pointer_resources, link) {
        struct wl_client *cl = wl_resource_get_client(p->resource);
        WmwlSurface *want = NULL;
        if (target != NULL && surface_client(target) == cl) want = target;
        if (p->focused != want) {
            uint32_t serial = wl_display_next_serial(h->display);
            NESTED_DEBUG("pointer focus %p -> %p (surface id=%u)\n", (void *)p->focused, (void *)want, want != NULL ? (unsigned)want->id : 0u);
            if (p->focused != NULL && p->focused->resource != NULL) {
                wl_pointer_send_leave(p->resource, serial, p->focused->resource);
            } else if (p->focused != NULL) {
                h->leave_null_attempts++;
            }
            if (want != NULL) {
                int32_t ox = 0, oy = 0;
                surface_origin(want, &ox, &oy);
                p->sx = h->pointer_x - (double)ox;
                p->sy = h->pointer_y - (double)oy;
                wl_pointer_send_enter(p->resource, serial, want->resource,
                                     wl_fixed_from_double(p->sx), wl_fixed_from_double(p->sy));
                p->enter_serial = serial;
                p->has_enter = 1;
                if (wmwl_pointer_frame_supported(
                        (uint32_t)wl_resource_get_version(p->resource)) != 0u)
                    wl_pointer_send_frame(p->resource);
            }
            p->focused = want;
        } else if (want != NULL && motion) {
            uint32_t time = now_ms();
            int32_t ox = 0, oy = 0;
            surface_origin(want, &ox, &oy);
            p->sx = h->pointer_x - (double)ox;
            p->sy = h->pointer_y - (double)oy;
            wl_pointer_send_motion(p->resource, time, wl_fixed_from_double(p->sx), wl_fixed_from_double(p->sy));
            if (wmwl_pointer_frame_supported(
                    (uint32_t)wl_resource_get_version(p->resource)) != 0u)
                wl_pointer_send_frame(p->resource);
        }
    }
    int cursor_after = client_cursor_presentation(h);
    if (cursor_before != cursor_after) cursor_presentation_changed(h);
}

void pointer_button_send(WmwlHost *h, uint32_t button, int pressed) {
    WmwlPtr *p;
    /* A press on an interactive layer menu (or away from an on-demand one)
     * updates the layer keyboard owner before the button is delivered. */
    if (pressed && h->session_lock == NULL && h->popup_grab == NULL) {
        WmwlSurface *hit = surface_at(h, (int32_t)h->pointer_x, (int32_t)h->pointer_y);
        WmwlSurface *under = surface_root(hit);
        if (under != NULL && under->role == WM_ROLE_LAYER) {
            layer_focus_user_request(h, under);
        }
        WmwlSurface *cur = layer_kbd_surface(h, h->layer_kbd_id);
        if (cur != NULL && cur != under && cur->kb_interactivity == WM_LAYER_KB_ON_DEMAND) {
            /* A click elsewhere dismisses an on-demand layer's focus. */
            h->layer_kbd_id = 0;
            keyboard_focus_update(h);
        }
        /* An override-redirect X11 menu loses the seat when the press lands
         * on something else (its own window keeps it until it unmaps). */
        if (h->xwl_kbd_id != 0 && (under == NULL || under->id != h->xwl_kbd_id)) {
            h->xwl_kbd_id = 0;
            keyboard_focus_update(h);
        }
    }
    /* A press on a visible border ring belongs to the WM: claim it (and its
     * matching release) instead of delivering it to the inner client surface.
     * This also covers DRM input, which calls this sender directly. */
    if (pressed) {
        uint32_t locked = h->session_lock != NULL ? 1u : 0u;
        uint32_t popup = h->popup_grab != NULL ? 1u : 0u;
        uint32_t drag = h->drag_active != 0 ? 1u : 0u;
        uint32_t over_border = 0u;
        if (locked == 0u && popup == 0u && drag == 0u &&
            wmwl_border_ring_surface_at(
                h, (int32_t)h->pointer_x, (int32_t)h->pointer_y) != NULL)
            over_border = 1u;
        if (wmwl_border_button_claim_press(
                locked, popup, drag, over_border) != 0u) {
            (void)claimed_button_add(h, button);
            return;
        }
    } else if (claimed_button_take(h, button)) {
        return;
    }
    uint32_t serial = wl_display_next_serial(h->display);
    h->last_pointer_serial = serial;
    uint32_t time = now_ms();
    wl_list_for_each(p, &h->pointer_resources, link) {
        if (p->focused == NULL) continue;
        wl_pointer_send_button(p->resource, serial, time, button,
                               pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
        if (wmwl_pointer_frame_supported(
                (uint32_t)wl_resource_get_version(p->resource)) != 0u)
            wl_pointer_send_frame(p->resource);
    }
}

/* Forward a key event to the focused client (in addition to the WM event).
 * While a session lock or popup grab is active the effective focus is the
 * lock surface / grab popup. */
void key_send_to_focus(WmwlHost *h, uint32_t evdev_code, int pressed) {
    WmwlSurface *target = input_keyboard_target(h);
    if (target == NULL) return;
    struct wl_client *cl = surface_client(target);
    WmwlKbd *k;
    uint32_t serial = wl_display_next_serial(h->display);
    h->last_key_serial = serial;
    uint32_t time = now_ms();
    wl_list_for_each(k, &h->keyboard_resources, link) {
        if (wl_resource_get_client(k->resource) != cl) continue;
        if (k->focused == NULL) continue;
        wl_keyboard_send_key(k->resource, serial, time, evdev_code,
                             pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
    }
}

/* host_key reserved the pending slot before publishing the WM event. */
int key_policy_defer(WmwlHost *h, uint32_t evdev_code, int pressed) {
    if (!h->key_policy) return 0;
    WmwlSurface *target = input_keyboard_target(h);
    h->pending_keys[h->pk_head] = (WmwlPendingKey){
        evdev_code, target ? target->id : 0, pressed, h->shortcut.serial,
    };
    h->pk_head = (h->pk_head + 1u) % h->event_capacity;
    return 1;
}

/* Blood returns the next state in the low byte and delivery in bit 8. */
extern uint32_t wmwl_key_transition(uint32_t state, uint32_t pressed,
                                    uint32_t consumed, uint32_t same_target);


int32_t wmwl_key_result(uint64_t handle, int32_t consumed) {
    WmwlHost *h = host_of(handle);
    if (!h || h->pk_head == h->pk_tail) return 0;
    WmwlPendingKey key = h->pending_keys[h->pk_tail];
    h->pk_tail = (h->pk_tail + 1u) % h->event_capacity;
    if (!wmwl_key_code_trackable(key.code)) return 1;
    uint32_t code = key.code;
    WmwlSurface *target = input_keyboard_target(h);
    int same = wmwl_key_same_target(
        target != NULL ? 1u : 0u, target != NULL ? target->id : 0u,
        key.target, h->key_state[code], h->key_target[code]) != 0u;
    uint32_t plan = wmwl_key_transition(h->key_state[code], key.pressed != 0,
                                         consumed != 0, same);
    uint64_t repeat_plan = wmwl_shortcut_repeat_plan(
        h->shortcut_timer != NULL ? 1u : 0u,
        code, h->shortcut.code, key.pressed != 0 ? 1u : 0u,
        key.serial == h->shortcut.serial ? 1u : 0u,
        h->repeat_rate, h->shortcut.keysym, consumed != 0 ? 1u : 0u,
        h->key_state[code], h->repeat_delay);
    uint32_t repeat_action = (uint32_t)(repeat_plan >> 32u);
    int32_t repeat_delay = (int32_t)(uint32_t)(repeat_plan & 0xFFFFFFFFu);
    if (repeat_action == INPUT_SHORTCUT_REPEAT_ARM) {
        wl_event_source_timer_update(h->shortcut_timer, repeat_delay);
    } else if (repeat_action == INPUT_SHORTCUT_REPEAT_CANCEL) {
        shortcut_cancel(h);
    }
    h->key_state[code] = (uint8_t)plan;
    h->key_target[code] = key.pressed ? key.target : 0;
    if (plan & 0x100u) key_send_to_focus(h, code, key.pressed);
    return 1;
}

int32_t wmwl_set_key_policy(uint64_t handle, int32_t enabled) {
    WmwlHost *h = host_of(handle);
    if (!h) return 0;
    if (!enabled) {
        while (wmwl_key_result(handle, 0)) {}
        memset(h->key_state, 0, sizeof h->key_state);
        memset(h->key_target, 0, sizeof h->key_target);
    }
    h->key_policy = enabled != 0;
    return 1;
}

void modifiers_send(WmwlHost *h) {
    WmwlKbd *k;
    uint32_t serial = wl_display_next_serial(h->display);
    wl_list_for_each(k, &h->keyboard_resources, link) {
        wl_keyboard_send_modifiers(k->resource, serial,
                                  h->mods_depressed, h->mods_latched,
                                  h->mods_locked, h->mods_group);
    }
    im_keyboard_grab_modifiers(h);
}

/* ------------------------------------------------------------------------- */
/* Seat: keyboard, pointer, touch                                             */
/* ------------------------------------------------------------------------- */

static const struct wl_keyboard_interface keyboard_impl = {
    .release = wmwl_resource_release,
};

static void keyboard_resource_destroy(struct wl_resource *res) {
    WmwlKbd *k = wl_resource_get_user_data(res);
    if (k == NULL) return;
    wl_list_remove(&k->link);
    free(k);
}

/* The buffer currently committed for a cursor surface. While an attach is
 * pending (between wl_surface.attach and commit) the previous committed
 * buffer is held_prev; after commit attach_pending is cleared and `buffer`
 * is the committed content. */
WmwlBuffer *cursor_surface_committed_buffer(WmwlSurface *s) {
    if (s == NULL) return NULL;
    if (s->attach_pending) return s->held_prev;
    return s->buffer;
}

/* Logical size of a cursor surface image: buffer dimensions swapped by
 * buffer_transform and divided by buffer_scale, or the viewporter
 * destination size when one is set (shared in input_host_policy). */
void cursor_surface_logical_size(WmwlSurface *s, WmwlBuffer *b,
                                 int32_t *logical_w, int32_t *logical_h) {
    uint64_t packed = wmwl_cursor_logical_size(
        s != NULL && b != NULL ? 1u : 0u,
        s != NULL && s->vp_dst_set ? 1u : 0u,
        s != NULL ? s->vp_dst_w : 0,
        s != NULL ? s->vp_dst_h : 0,
        s != NULL ? s->buffer_transform : 0,
        b != NULL ? b->w : 0,
        b != NULL ? b->h : 0,
        s != NULL ? surface_scale(s) : 1);
    int32_t lw = (int32_t)(uint32_t)(packed & 0xFFFFFFFFu);
    int32_t lh = (int32_t)(uint32_t)(packed >> 32u);
    if (logical_w != NULL) *logical_w = lw;
    if (logical_h != NULL) *logical_h = lh;
}

/* Clamp a surface-local hotspot into the cursor image bounds. Negative
 * values clamp to the leading edge and large/overflowing values clamp to the
 * last pixel (the same inclusive convention the xcursor theme reader uses). */
int32_t cursor_clamp_hotspot(int32_t hotspot, int32_t logical_extent) {
    return wmwl_cursor_clamp_hotspot(hotspot, logical_extent);
}

/* Effective cursor presentation: the stored client cursor only applies while
 * the requesting client currently owns pointer focus (one of its wl_pointer
 * resources is focused on one of its surfaces); otherwise the compositor's
 * shape cursor is shown. */
int client_cursor_presentation(WmwlHost *h) {
    if (h == NULL) return 0;
    int focused = 0;
    if (h->client_cursor_client != NULL && h->client_cursor_mode != 0 && !h->wm_cursor_active) {
        WmwlPtr *p;
        wl_list_for_each(p, &h->pointer_resources, link) {
            if (wl_resource_get_client(p->resource) != h->client_cursor_client) continue;
            if (p->focused != NULL) { focused = 1; break; }
        }
    }
    int surface_live = h->client_cursor_surface != NULL;
    int surface_same = surface_live && h->client_cursor_client != NULL &&
        surface_client(h->client_cursor_surface) == h->client_cursor_client;
    return (int)wmwl_client_cursor_presentation(
        h->wm_cursor_active != 0 ? 1u : 0u,
        (uint32_t)h->client_cursor_mode,
        h->client_cursor_client != NULL ? 1u : 0u,
        focused != 0 ? 1u : 0u,
        surface_live != 0 ? 1u : 0u,
        surface_same != 0 ? 1u : 0u);
}

void cursor_presentation_changed(WmwlHost *h) {
    if (h == NULL) return;
    mark_dirty(h);
    host_ensure_cursor(h);
}

/* Hash of commit generations in the cursor surface tree so child subsurface
 * commits invalidate textures/capture just like main-surface commits. */
static uint32_t cursor_tree_signature(WmwlSurface *s) {
    if (s == NULL) return 0;
    uint32_t sig = ((uint32_t)s->commit_gen * 2654435761u) ^ (uint32_t)(uintptr_t)s;
    WmwlSurface *child;
    wl_list_for_each(child, &s->subsurfaces, link_sub) {
        uint32_t cs = cursor_tree_signature(child);
        sig = (sig ^ (cs + 0x9e3779b9u + (sig << 6) + (sig >> 2)));
    }
    return sig != 0 ? sig : 1u;
}

static void cursor_tree_invalidate(WmwlSurface *s) {
    if (s == NULL) return;
    WmwlBuffer *b = cursor_surface_committed_buffer(s);
    if (b != NULL && b->tex_valid) {
        b->tex_valid = 0;
        b->tex_commit_gen = s->commit_gen;
    }
    WmwlSurface *child;
    wl_list_for_each(child, &s->subsurfaces, link_sub) cursor_tree_invalidate(child);
}

void cursor_surface_sync(WmwlHost *h, int notify_capture) {
    if (h == NULL || h->client_cursor_mode != 1 || h->client_cursor_surface == NULL)
        return;
    WmwlSurface *s = h->client_cursor_surface;
    uint32_t sig = cursor_tree_signature(s);
    if ((uint32_t)h->client_cursor_commit_gen == sig) return;
    h->client_cursor_commit_gen = (int)sig;
    cursor_tree_invalidate(s);
    mark_dirty(h);
    if (notify_capture) image_capture_cursor_changed(h);
}

static void cursor_remove_listener(WmwlHost *h) {
    if (h->client_cursor_listener_added) {
        wl_list_remove(&h->client_cursor_destroy_listener.link);
        h->client_cursor_listener_added = 0;
    }
}

static void cursor_surface_destroyed(struct wl_listener *listener, void *data) {
    (void)data;
    WmwlHost *h = wl_container_of(listener, h, client_cursor_destroy_listener);
    h->client_cursor_listener_added = 0;
    h->client_cursor_surface = NULL;
    if (wmwl_cursor_surface_destroy_resets((uint32_t)h->client_cursor_mode) != 0u) {
        h->client_cursor_mode = 0;
        h->client_cursor_client = NULL;
        h->client_cursor_hot_x = 0;
        h->client_cursor_hot_y = 0;
        h->client_cursor_commit_gen = 0;
        if (h->open) cursor_presentation_changed(h);
    }
}

static void cursor_set_surface_listener(WmwlHost *h, WmwlSurface *s) {
    cursor_remove_listener(h);
    h->client_cursor_surface = s;
    if (s != NULL && s->resource != NULL) {
        h->client_cursor_destroy_listener.notify = cursor_surface_destroyed;
        wl_resource_add_destroy_listener(s->resource, &h->client_cursor_destroy_listener);
        h->client_cursor_listener_added = 1;
    }
}

static void cursor_clear_surface(WmwlHost *h) {
    cursor_remove_listener(h);
    h->client_cursor_surface = NULL;
}

/* Retain the latest shape request even while a WM gesture owns presentation. */
void cursor_apply_app_shape(WmwlHost *h, uint32_t shape, uint32_t kind) {
    cursor_clear_surface(h);
    h->client_cursor_mode = INPUT_CURSOR_MODE_NONE;
    h->client_cursor_client = NULL;
    h->app_cursor_shape = shape;
    h->app_cursor_kind = kind;
    if (wmwl_cursor_app_shape_visible(h->wm_cursor_active != 0 ? 1u : 0u) != 0u) {
        h->cursor_shape = shape;
        h->cursor_kind = kind;
        cursor_presentation_changed(h);
    }
}

static void cursor_set_apply_plan(WmwlHost *h, struct wl_client *client,
                                  WmwlSurface *s, int32_t hot_x, int32_t hot_y,
                                  const CursorSetPlan *plan) {
    if (plan->action == INPUT_CURSOR_ACT_IGNORE) return;
    if (plan->clear_surface != 0u) cursor_clear_surface(h);
    h->client_cursor_mode = (int)plan->next_mode;
    h->client_cursor_client = client;
    if (plan->reset_hot != 0u) {
        h->client_cursor_hot_x = 0;
        h->client_cursor_hot_y = 0;
    }
    if (plan->set_hot != 0u) {
        h->client_cursor_hot_x = hot_x;
        h->client_cursor_hot_y = hot_y;
    }
    if (plan->set_listener != 0u && s != NULL) cursor_set_surface_listener(h, s);
    if (plan->reset_commit_gen != 0u) {
        h->client_cursor_commit_gen = s != NULL ? (int)cursor_tree_signature(s) : 0;
    }
    if (plan->notify != 0u) cursor_presentation_changed(h);
}

static void pointer_set_cursor(struct wl_client *client, struct wl_resource *res,
                               uint32_t serial, struct wl_resource *surface,
                               int32_t hot_x, int32_t hot_y) {
    WmwlPtr *p = wl_resource_get_user_data(res);
    if (p == NULL || p->host == NULL) return;
    WmwlHost *h = p->host;
    /* The serial must match the latest wl_pointer.enter serial sent to this
     * client; otherwise the request is ignored. */
    if (wmwl_cursor_serial_ok(p->has_enter != 0 ? 1u : 0u,
                              serial == p->enter_serial ? 1u : 0u) == 0u)
        return;
    int focused = p->focused != NULL;
    if (surface == NULL) {
        CursorSetPlan plan;
        memset(&plan, 0, sizeof plan);
        wmwl_cursor_set_plan(
            focused ? 1u : 0u, 1u,
            (uint32_t)h->client_cursor_mode,
            h->client_cursor_client != NULL ? 1u : 0u,
            h->client_cursor_client == client ? 1u : 0u,
            h->client_cursor_surface != NULL ? 1u : 0u,
            0u, &plan);
        cursor_set_apply_plan(h, client, NULL, 0, 0, &plan);
        return;
    }
    WmwlSurface *s = wl_resource_get_user_data(surface);
    if (s == NULL || s->host != h || s->resource == NULL) return;
    if (surface_client(s) != client) return;
    uint32_t associated = 0u;
    if (s->xdg_surface != NULL) associated |= SURFACE_CURSOR_HAS_XDG_SURFACE;
    if (s->layer_surface != NULL) associated |= SURFACE_CURSOR_HAS_LAYER_SURFACE;
    if (s->subsurface_res != NULL) associated |= SURFACE_CURSOR_HAS_SUBSURFACE;
    if (s->input_popup_role) associated |= SURFACE_CURSOR_HAS_INPUT_POPUP;
    if (s->xdg_toplevel != NULL) associated |= SURFACE_CURSOR_HAS_XDG_TOPLEVEL;
    if (s->xdg_popup != NULL) associated |= SURFACE_CURSOR_HAS_XDG_POPUP;
    uint64_t role_result = wmwl_surface_role_cursor((uint32_t)s->role, associated);
    uint32_t role_action = (uint32_t)(role_result >> 32u);
    if (role_action != SURFACE_ROLE_OK) {
        wl_resource_post_error(res, WL_POINTER_ERROR_ROLE,
                               "surface already has another role");
        return;
    }
    /* This request gives the surface the cursor role even when the focus
     * gate below leaves the effective image unchanged. */
    s->role = (int)(role_result & 0xFFFFFFFFu);
    CursorSetPlan plan;
    memset(&plan, 0, sizeof plan);
    wmwl_cursor_set_plan(
        focused ? 1u : 0u, 0u,
        (uint32_t)h->client_cursor_mode,
        h->client_cursor_client != NULL ? 1u : 0u,
        h->client_cursor_client == client ? 1u : 0u,
        h->client_cursor_surface != NULL ? 1u : 0u,
        h->client_cursor_surface == s ? 1u : 0u,
        &plan);
    cursor_set_apply_plan(h, client, s, hot_x, hot_y, &plan);
}

static const struct wl_pointer_interface pointer_impl = {
    .set_cursor = pointer_set_cursor,
    .release = wmwl_resource_release,
};

static void pointer_resource_destroy(struct wl_resource *res) {
    WmwlPtr *p = wl_resource_get_user_data(res);
    if (p == NULL) return;
    WmwlHost *h = p->host;
    struct wl_client *cl = wl_resource_get_client(res);
    relative_ptrs_pointer_gone(p);
    gestures_pointer_gone(p);
    wl_list_remove(&p->link);
    free(p);
    if (h != NULL) {
        int same_client = h->client_cursor_client == cl;
        int still_has_pointer = 0;
        if (same_client && h->client_cursor_mode != 0) {
            WmwlPtr *q;
            wl_list_for_each(q, &h->pointer_resources, link) {
                if (wl_resource_get_client(q->resource) == cl) { still_has_pointer = 1; break; }
            }
        }
        if (wmwl_cursor_pointer_destroy_resets(
                (uint32_t)h->client_cursor_mode, same_client ? 1u : 0u,
                still_has_pointer != 0 ? 1u : 0u) != 0u) {
            cursor_clear_surface(h);
            h->client_cursor_mode = 0;
            h->client_cursor_client = NULL;
            h->client_cursor_hot_x = 0;
            h->client_cursor_hot_y = 0;
            h->client_cursor_commit_gen = 0;
            if (h->open) cursor_presentation_changed(h);
        }
    }
}

static void seat_caps_send(WmwlHost *h, struct wl_resource *res) {
    uint32_t caps = wmwl_seat_capabilities(
        h != NULL && h->touch_available ? 1u : 0u);
    wl_seat_send_capabilities(res, caps);
}

void seat_capabilities_update(WmwlHost *h) {
    if (h == NULL) return;
    WmwlSeatRes *sr;
    wl_list_for_each(sr, &h->seat_resources, link) {
        seat_caps_send(h, sr->resource);
    }
}

static const struct wl_touch_interface touch_impl = {
    .release = wmwl_resource_release,
};

static void touch_resource_destroy(struct wl_resource *res) {
    WmwlTouch *t = wl_resource_get_user_data(res);
    if (t == NULL) return;
    wl_list_remove(&t->link);
    free(t);
}

static WmwlHost *seat_res_host(struct wl_resource *res) {
    WmwlSeatRes *sr = wl_resource_get_user_data(res);
    return sr != NULL && sr->host != NULL ? sr->host : &g_host;
}

static void seat_get_pointer(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    WmwlHost *h = seat_res_host(res);
    struct wl_resource *r = wl_resource_create(client, &wl_pointer_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlPtr *p = calloc(1, sizeof *p);
    if (p == NULL) {
        wl_resource_destroy(r);
        wl_client_post_no_memory(client);
        return;
    }
    p->resource = r;
    p->host = h;
    wl_list_insert(&h->pointer_resources, &p->link);
    wl_resource_set_implementation(r, &pointer_impl, p, pointer_resource_destroy);
    /* If the pointer is already over one of this client's surfaces, enter. */
    WmwlSurface *under = input_pointer_target(h);
    if (under != NULL && surface_client(under) == client) {
        uint32_t serial = wl_display_next_serial(h->display);
        p->focused = under;
        int32_t ox = 0, oy = 0;
        surface_origin(under, &ox, &oy);
        p->sx = h->pointer_x - (double)ox;
        p->sy = h->pointer_y - (double)oy;
        wl_pointer_send_enter(r, serial, under->resource,
                             wl_fixed_from_double(p->sx), wl_fixed_from_double(p->sy));
        p->enter_serial = serial;
        p->has_enter = 1;
        if (wmwl_pointer_frame_supported(
                (uint32_t)wl_resource_get_version(r)) != 0u)
            wl_pointer_send_frame(r);
    }
}

static void seat_get_keyboard(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    WmwlHost *h = seat_res_host(res);
    struct wl_resource *r = wl_resource_create(client, &wl_keyboard_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlKbd *k = calloc(1, sizeof *k);
    if (k == NULL) {
        wl_resource_destroy(r);
        wl_client_post_no_memory(client);
        return;
    }
    k->resource = r;
    wl_list_insert(&h->keyboard_resources, &k->link);
    wl_resource_set_implementation(r, &keyboard_impl, k, keyboard_resource_destroy);
    send_keymap_to(h, r);
    if (wmwl_seat_repeat_info_supported(
            (uint32_t)wl_resource_get_version(r)) != 0u)
        wl_keyboard_send_repeat_info(r, h->repeat_rate, h->repeat_delay);
    WmwlSurface *target = input_keyboard_target(h);
    if (target != NULL && surface_client(target) == client) {
        struct wl_array keys;
        wl_array_init(&keys);
        wl_keyboard_send_enter(r, wl_display_next_serial(h->display), target->resource, &keys);
        wl_array_release(&keys);
        k->focused = target;
    }
}

static void seat_get_touch(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    WmwlHost *h = seat_res_host(res);
    struct wl_resource *r = wl_resource_create(client, &wl_touch_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlTouch *t = calloc(1, sizeof *t);
    if (t == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    t->resource = r;
    wl_list_insert(&h->touch_resources, &t->link);
    wl_resource_set_implementation(r, &touch_impl, t, touch_resource_destroy);
}

static void seat_resource_destroy(struct wl_resource *res) {
    WmwlSeatRes *sr = wl_resource_get_user_data(res);
    if (sr == NULL) return;
    wl_list_remove(&sr->link);
    free(sr);
}

static const struct wl_seat_interface seat_impl = {
    .get_pointer = seat_get_pointer,
    .get_keyboard = seat_get_keyboard,
    .get_touch = seat_get_touch,
    .release = wmwl_resource_release,
};

void seat_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    WmwlHost *h = data != NULL ? data : &g_host;
    struct wl_resource *res = wl_resource_create(client, &wl_seat_interface, version, id);
    if (res == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlSeatRes *sr = calloc(1, sizeof *sr);
    if (sr == NULL) {
        wl_resource_destroy(res);
        wl_client_post_no_memory(client);
        return;
    }
    sr->resource = res;
    sr->host = h;
    wl_list_insert(&h->seat_resources, &sr->link);
    wl_resource_set_implementation(res, &seat_impl, sr, seat_resource_destroy);
    seat_caps_send(h, res);
    if (wmwl_seat_bind_sends_name(version) != 0u) wl_seat_send_name(res, "seat0");
}
void xkb_teardown(WmwlHost *h) {
    if (h->xkb_state != NULL) xkb_state_unref(h->xkb_state);
    if (h->xkb_keymap != NULL) xkb_keymap_unref(h->xkb_keymap);
    if (h->xkb_ctx != NULL) xkb_context_unref(h->xkb_ctx);
    free(h->keymap_str);
    h->xkb_state = NULL;
    h->xkb_keymap = NULL;
    h->xkb_ctx = NULL;
    h->keymap_str = NULL;
    h->keymap_size = 0;
    h->xkb_layout_configured = 0;
}
int32_t wmwl_pointer_location(uint64_t handle, WmwlPoint *out) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || out == NULL) return 0;
    out->x = (int32_t)h->pointer_x;
    out->y = (int32_t)h->pointer_y;
    return 1;
}

uint32_t wmwl_numlock_mask(uint64_t handle) {
    (void)handle;
    return 0; /* NumLock is stripped from mods in x11_mods_of (documented). */
}

int32_t wmwl_warp_pointer(uint64_t handle, int32_t x, int32_t y) {
    (void)handle; (void)x; (void)y;
    /* Wayland has no way to warp the host pointer. The WM's WarpPointer
     * effects are unsupported on this backend (reported). */
    return 0;
}

int32_t wmwl_test_inject_key(uint64_t handle, uint32_t keycode, int32_t pressed) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    host_key(h, keycode, pressed != 0);
    return 1;
}

int32_t wmwl_test_inject_pointer(uint64_t handle, int32_t x, int32_t y, uint32_t button, int32_t pressed) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    host_pointer_motion(h, (double)x, (double)y);
    if (button != 0) host_pointer_button(h, button, pressed != 0);
    return 1;
}

/* Capabilities the parent seat announced (WL_SEAT_CAPABILITY_* bits), or 0
 * when no seat/capabilities were ever dispatched. */
uint32_t wmwl_test_seat_caps(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    return h->host_seat_caps;
}

/* --- keyboard layout native test hooks ---------------------------------- */

int32_t wmwl_test_keyboard_raw_keysym(uint64_t handle, uint32_t evdev) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    return (int32_t)xkb_raw_keysym(h, (xkb_keycode_t)(evdev + 8u));
}
