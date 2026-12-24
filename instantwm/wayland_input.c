/*
 * wayland_input.c - xkb keymap/state, seat, focus routing, keyboard/pointer/touch event senders.
 *
 * Split from wayland_host.c; behaviour is unchanged. The private
 * interface shared with the other modules is wayland_host.h.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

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
     * 0, so strip it here instead (documented). */
    uint32_t mod2 = (xkb_state_mod_name_is_active(st, "Mod2", XKB_STATE_MODS_EFFECTIVE) > 0
                     && xkb_state_mod_name_is_active(st, XKB_MOD_NAME_NUM, XKB_STATE_MODS_EFFECTIVE) <= 0) ? 1u : 0u;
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
    if (h->session_lock != NULL) return h->lock_focus;
    if (h->popup_grab != NULL) return h->popup_grab;
    if (h->layer_kbd_id != 0) {
        WmwlSurface *ls = surface_by_id(h, h->layer_kbd_id);
        if (ls != NULL && ls->layer_mapped) return ls;
    }
    if (h->xwl_kbd_id != 0) {
        WmwlSurface *xs = surface_by_id(h, h->xwl_kbd_id);
        if (xs != NULL) return xs;
    }
    return h->focused;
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
 * per event-loop tick (xwl_process_pending) because a layer maps on buffer
 * commit, which no hook of this module owns. */
void layer_focus_reconcile(WmwlHost *h) {
    if (h->session_lock != NULL && h->session_lock->active) return;
    /* Layer arrangement (size configures, placement) runs on the same tick:
     * a layer maps or resizes on buffer commit, which has no hook here. */
    layer_arrange(h);
    WmwlSurface *cur = layer_kbd_surface(h, h->layer_kbd_id);
    if (cur == NULL) h->layer_kbd_id = 0;
    WmwlSurface *auto_s = layer_topmost_exclusive(h);
    if (auto_s != NULL) {
        /* Keep an exclusive surface that is at least as high; an on-demand
         * focus always yields to a newly mapped exclusive one. */
        int keep = cur != NULL && cur->kb_interactivity == WM_LAYER_KB_EXCLUSIVE
                && cur->layer >= auto_s->layer;
        if (!keep) h->layer_kbd_id = auto_s->id;
    }
    keyboard_focus_update(h);
    /* A surface that appeared under a stationary cursor must still get
     * wl_pointer.enter: menus map from a click, no motion follows. */
    pointer_focus_update(h, 0);
}

/* A pointer press over an interactive layer surface focuses it (on-demand). */
void layer_focus_user_request(WmwlHost *h, WmwlSurface *s) {
    if (h->session_lock != NULL) return;
    if (s == NULL || layer_kbd_surface(h, s->id) == NULL) return;
    if (layer_focus_policy(s->layer, s->kb_interactivity, 1, 1) != WM_LAYER_FOCUS_USER) return;
    WmwlSurface *auto_s = layer_topmost_exclusive(h);
    if (auto_s != NULL && auto_s->layer > s->layer) return;
    h->layer_kbd_id = s->id;
    keyboard_focus_update(h);
}

/* Whether an exclusive layer surface currently owns the keyboard (WM
 * shortcuts are withheld then, like the Rust original's ShortcutSuppression). */
int layer_exclusive_focused(WmwlHost *h) {
    WmwlSurface *s = layer_kbd_surface(h, h->layer_kbd_id);
    return s != NULL && s->kb_interactivity == WM_LAYER_KB_EXCLUSIVE;
}


/* Mirrors surface_visible_at in wayland_core.c: mapped/layer/popup/lock with
 * a buffer, inside its content rectangle. */
static int border_hit_content_at(WmwlSurface *s, int32_t x, int32_t y) {
    if (!s->wm_mapped && !s->layer_mapped && s->role != WM_ROLE_POPUP && s->role != WM_ROLE_LOCK)
        return 0;
    if (!s->buffer) return 0;
    int32_t w = s->sw > 0 ? s->sw : s->bw;
    int32_t ht = s->sh > 0 ? s->sh : s->bh;
    return x >= s->sx && x < s->sx + w && y >= s->sy && y < s->sy + ht;
}

/* Topmost mapped toplevel whose visible border ring contains (x, y). Mirrors
 * render_scene's stacking: bars occlude, top layers occlude, toplevels are
 * tested topmost first (content wins over lower rings), then popups and
 * bottom layers. Returns NULL over content, bars, layers and empty root. */
WmwlSurface *wmwl_border_ring_surface_at(WmwlHost *h, int32_t x, int32_t y) {
    if (h == NULL) return NULL;
    for (int i = 0; i < h->bar_count; i++) {
        WmwlBar *b = &h->bars[i];
        if (x >= b->x && x < b->x + b->w && y >= b->y && y < b->y + b->h) return NULL;
    }
    WmwlSurface *s;
    for (int l = 3; l >= 2; l--) {
        wl_list_for_each_reverse(s, &h->layers[l], link_layer) {
            if (border_hit_content_at(s, x, y)) return NULL;
        }
    }
    for (s = wl_container_of(h->stack.next, s, link_stack);
         &s->link_stack != &h->stack;
         s = wl_container_of(s->link_stack.next, s, link_stack)) {
        if (!border_hit_content_at(s, x, y)) {
            /* Not the content rect; check the WM-drawn border ring. */
            int mapped = s->wm_mapped || s->layer_mapped || s->role == WM_ROLE_POPUP
                || s->role == WM_ROLE_LOCK;
            if (!mapped || !s->buffer) continue;
            int32_t w = s->sw > 0 ? s->sw : s->bw;
            int32_t ht = s->sh > 0 ? s->sh : s->bh;
            int32_t bw = s->border_w > 0 ? s->border_w : 0;
            if (s->wm_mapped && bw > 0) {
                int32_t ox = s->sx - bw, oy = s->sy - bw;
                int32_t ow = w + 2 * bw, oh = ht + 2 * bw;
                if (x >= ox && x < ox + ow && y >= oy && y < oy + oh) return s;
            }
            continue;
        }
        return NULL; /* content of the topmost toplevel */
    }
    wl_list_for_each_reverse(s, &h->popups, link_popup) {
        if (border_hit_content_at(s, x, y)) return NULL;
    }
    for (int l = 1; l >= 0; l--) {
        wl_list_for_each_reverse(s, &h->layers[l], link_layer) {
            if (border_hit_content_at(s, x, y)) return NULL;
        }
    }
    return NULL;
}

static int claimed_button_add(WmwlHost *h, uint32_t button) {
    for (uint32_t i = 0; i < h->wm_claimed_button_count; i++) {
        if (h->wm_claimed_buttons[i] == button) return 0;
    }
    if (h->wm_claimed_button_count >= 8u) return 0;
    h->wm_claimed_buttons[h->wm_claimed_button_count++] = button;
    return 1;
}

static int claimed_button_take(WmwlHost *h, uint32_t button) {
    for (uint32_t i = 0; i < h->wm_claimed_button_count; i++) {
        if (h->wm_claimed_buttons[i] == button) {
            h->wm_claimed_buttons[i] = h->wm_claimed_buttons[h->wm_claimed_button_count - 1u];
            h->wm_claimed_button_count--;
            return 1;
        }
    }
    return 0;
}

/* Effective pointer focus, same redirection plus hit testing normally. */
static WmwlSurface *input_pointer_target(WmwlHost *h) {
    if (h->session_lock != NULL) return h->lock_focus;
    if (h->popup_grab != NULL) return h->popup_grab;
    /* A topmost visible border ring is a WM handle: do not focus the client
     * surface underneath it. */
    if (wmwl_border_ring_surface_at(h, (int32_t)h->pointer_x, (int32_t)h->pointer_y) != NULL)
        return NULL;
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
                p->sx = h->pointer_x - (want->sx - surface_geo_x(want));
                p->sy = h->pointer_y - (want->sy - surface_geo_y(want));
                wl_pointer_send_enter(p->resource, serial, want->resource,
                                     wl_fixed_from_double(p->sx), wl_fixed_from_double(p->sy));
                if (wl_resource_get_version(p->resource) >= 5) wl_pointer_send_frame(p->resource);
            }
            p->focused = want;
        } else if (want != NULL && motion) {
            uint32_t time = now_ms();
            p->sx = h->pointer_x - (want->sx - surface_geo_x(want));
            p->sy = h->pointer_y - (want->sy - surface_geo_y(want));
            wl_pointer_send_motion(p->resource, time, wl_fixed_from_double(p->sx), wl_fixed_from_double(p->sy));
            if (wl_resource_get_version(p->resource) >= 5) wl_pointer_send_frame(p->resource);
        }
    }
}

void pointer_button_send(WmwlHost *h, uint32_t button, int pressed) {
    WmwlPtr *p;
    /* A press on an interactive layer menu (or away from an on-demand one)
     * updates the layer keyboard owner before the button is delivered. */
    if (pressed && h->session_lock == NULL && h->popup_grab == NULL) {
        WmwlSurface *under = surface_at(h, (int32_t)h->pointer_x, (int32_t)h->pointer_y);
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
        if (h->session_lock == NULL && h->popup_grab == NULL && !h->drag_active
            && wmwl_border_ring_surface_at(h, (int32_t)h->pointer_x, (int32_t)h->pointer_y) != NULL) {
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
        if (wl_resource_get_version(p->resource) >= 5) wl_pointer_send_frame(p->resource);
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

/* Deferred key policy (Rust FilterResult::Forward/Intercept): host_key queues
 * the event for the WM and holds the client-side key until the Blood policy
 * reports whether the WM consumed it. Returns 1 when queued (deferred), 0
 * when the caller should forward immediately (policy disabled or queue full). */
int key_policy_defer(WmwlHost *h, uint32_t evdev_code, int pressed) {
    if (!h->key_policy) return 0;
    uint32_t next = (h->pk_head + 1u) % WM_EVENT_CAP;
    if (next == h->pk_tail) return 0;
    h->pk_code[h->pk_head] = evdev_code;
    h->pk_pressed[h->pk_head] = pressed ? 1u : 0u;
    h->pk_head = next;
    return 1;
}

int32_t wmwl_set_key_policy(uint64_t handle, int32_t enabled) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    h->key_policy = enabled != 0;
    if (!h->key_policy) {
        while (h->pk_tail != h->pk_head) {
            uint32_t code = h->pk_code[h->pk_tail];
            int pressed = h->pk_pressed[h->pk_tail] != 0;
            h->pk_tail = (h->pk_tail + 1u) % WM_EVENT_CAP;
            key_send_to_focus(h, code, pressed);
        }
        memset(h->key_forwarded, 0, sizeof h->key_forwarded);
        memset(h->key_suppressed, 0, sizeof h->key_suppressed);
    } else {
        h->pk_head = h->pk_tail = 0;
    }
    return 1;
}

/* Blood policy outcome for the oldest pending key event. `consumed` is the
 * WM's verdict for a press; releases follow the press that started the hold
 * (a consumed press suppresses its release even if a repeat slipped through). */
int32_t wmwl_key_result(uint64_t handle, int32_t consumed) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    if (h->pk_tail == h->pk_head) return 0;
    uint32_t code = h->pk_code[h->pk_tail];
    int pressed = h->pk_pressed[h->pk_tail] != 0;
    h->pk_tail = (h->pk_tail + 1u) % WM_EVENT_CAP;
    unsigned idx = code < WM_KEY_STATE_CAP ? code : 0u;
    int forward = 0;
    if (pressed) {
        if (consumed != 0) {
            h->key_suppressed[idx] = 1u;
            h->key_forwarded[idx] = 0u;
        } else if (!h->key_suppressed[idx]) {
            h->key_forwarded[idx] = 1u;
            forward = 1;
        }
    } else {
        forward = h->key_forwarded[idx] != 0 && h->key_suppressed[idx] == 0;
        h->key_forwarded[idx] = 0u;
        h->key_suppressed[idx] = 0u;
    }
    if (forward) key_send_to_focus(h, code, pressed);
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

static void keyboard_release_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wl_keyboard_interface keyboard_impl = {
    .release = keyboard_release_req,
};

static void keyboard_resource_destroy(struct wl_resource *res) {
    WmwlKbd *k = wl_resource_get_user_data(res);
    if (k == NULL) return;
    wl_list_remove(&k->link);
    free(k);
}

static void pointer_set_cursor(struct wl_client *client, struct wl_resource *res,
                               uint32_t serial, struct wl_resource *surface,
                               int32_t hot_x, int32_t hot_y) {
    (void)client; (void)res; (void)serial; (void)surface; (void)hot_x; (void)hot_y;
    /* TODO: client cursor surfaces (we draw a built-in host cursor instead). */
}

static void pointer_release_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wl_pointer_interface pointer_impl = {
    .set_cursor = pointer_set_cursor,
    .release = pointer_release_req,
};

static void pointer_resource_destroy(struct wl_resource *res) {
    WmwlPtr *p = wl_resource_get_user_data(res);
    if (p == NULL) return;
    relative_ptrs_pointer_gone(p);
    gestures_pointer_gone(p);
    wl_list_remove(&p->link);
    free(p);
}

static void touch_release_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void seat_caps_send(WmwlHost *h, struct wl_resource *res) {
    uint32_t caps = WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD;
    if (h != NULL && h->touch_available) caps |= WL_SEAT_CAPABILITY_TOUCH;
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
    .release = touch_release_req,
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
    wl_list_insert(&h->pointer_resources, &p->link);
    wl_resource_set_implementation(r, &pointer_impl, p, pointer_resource_destroy);
    /* If the pointer is already over one of this client's surfaces, enter. */
    WmwlSurface *under = input_pointer_target(h);
    if (under != NULL && surface_client(under) == client) {
        uint32_t serial = wl_display_next_serial(h->display);
        p->focused = under;
        p->sx = h->pointer_x - (under->sx - surface_geo_x(under));
        p->sy = h->pointer_y - (under->sy - surface_geo_y(under));
        wl_pointer_send_enter(r, serial, under->resource,
                             wl_fixed_from_double(p->sx), wl_fixed_from_double(p->sy));
        if (wl_resource_get_version(r) >= 5) wl_pointer_send_frame(r);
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
    if (wl_resource_get_version(r) >= 4) wl_keyboard_send_repeat_info(r, h->repeat_rate, h->repeat_delay);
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

static void seat_release_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct wl_seat_interface seat_impl = {
    .get_pointer = seat_get_pointer,
    .get_keyboard = seat_get_keyboard,
    .get_touch = seat_get_touch,
    .release = seat_release_req,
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
    if (version >= 2) wl_seat_send_name(res, "seat0");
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
