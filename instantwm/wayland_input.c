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
                if (wl_resource_get_version(p->resource) >= 5) wl_pointer_send_frame(p->resource);
            }
            p->focused = want;
        } else if (want != NULL && motion) {
            uint32_t time = now_ms();
            int32_t ox = 0, oy = 0;
            surface_origin(want, &ox, &oy);
            p->sx = h->pointer_x - (double)ox;
            p->sy = h->pointer_y - (double)oy;
            wl_pointer_send_motion(p->resource, time, wl_fixed_from_double(p->sx), wl_fixed_from_double(p->sy));
            if (wl_resource_get_version(p->resource) >= 5) wl_pointer_send_frame(p->resource);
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

static int cursor_transform_swaps(int32_t transform) {
    return transform == 1 || transform == 3 || transform == 5 || transform == 7;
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
 * destination size when one is set. */
void cursor_surface_logical_size(WmwlSurface *s, WmwlBuffer *b,
                                 int32_t *logical_w, int32_t *logical_h) {
    int32_t lw = 1, lh = 1;
    if (s != NULL && b != NULL) {
        if (s->vp_dst_set) {
            lw = s->vp_dst_w > 0 ? s->vp_dst_w : 1;
            lh = s->vp_dst_h > 0 ? s->vp_dst_h : 1;
        } else {
            int swaps = cursor_transform_swaps(s->buffer_transform);
            int32_t tw = swaps ? b->h : b->w;
            int32_t th = swaps ? b->w : b->h;
            int32_t sc = surface_scale(s);
            if (sc < 1) sc = 1;
            lw = tw / sc;
            lh = th / sc;
            if (lw < 1) lw = 1;
            if (lh < 1) lh = 1;
        }
    }
    if (logical_w != NULL) *logical_w = lw;
    if (logical_h != NULL) *logical_h = lh;
}

/* Clamp a surface-local hotspot into the cursor image bounds. Negative
 * values clamp to the leading edge and large/overflowing values clamp to the
 * last pixel (the same inclusive convention the xcursor theme reader uses). */
int32_t cursor_clamp_hotspot(int32_t hotspot, int32_t logical_extent) {
    if (logical_extent <= 0) return 0;
    if (hotspot < 0) return 0;
    if (hotspot >= logical_extent) return logical_extent - 1;
    return hotspot;
}

/* Effective cursor presentation: the stored client cursor only applies while
 * the requesting client currently owns pointer focus (one of its wl_pointer
 * resources is focused on one of its surfaces); otherwise the compositor's
 * shape cursor is shown. */
int client_cursor_presentation(WmwlHost *h) {
    if (h == NULL || h->wm_cursor_active || h->client_cursor_mode == 0 || h->client_cursor_client == NULL)
        return 0;
    int focused = 0;
    WmwlPtr *p;
    wl_list_for_each(p, &h->pointer_resources, link) {
        if (wl_resource_get_client(p->resource) != h->client_cursor_client) continue;
        if (p->focused != NULL) { focused = 1; break; }
    }
    if (!focused) return 0;
    if (h->client_cursor_mode == 2) return 2;
    if (h->client_cursor_surface == NULL) return 0;
    if (surface_client(h->client_cursor_surface) != h->client_cursor_client) return 0;
    return 1;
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
    if (h->client_cursor_mode == 1) {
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
    h->client_cursor_mode = 0;
    h->client_cursor_client = NULL;
    h->app_cursor_shape = shape;
    h->app_cursor_kind = kind;
    if (!h->wm_cursor_active) {
        h->cursor_shape = shape;
        h->cursor_kind = kind;
        cursor_presentation_changed(h);
    }
}

static void pointer_set_cursor(struct wl_client *client, struct wl_resource *res,
                               uint32_t serial, struct wl_resource *surface,
                               int32_t hot_x, int32_t hot_y) {
    WmwlPtr *p = wl_resource_get_user_data(res);
    if (p == NULL || p->host == NULL) return;
    WmwlHost *h = p->host;
    /* The serial must match the latest wl_pointer.enter serial sent to this
     * client; otherwise the request is ignored. */
    if (!p->has_enter || serial != p->enter_serial) return;
    int focused = p->focused != NULL;
    if (surface == NULL) {
        int current = h->client_cursor_mode != 0 && h->client_cursor_client == client;
        if (!focused && !current) return;
        cursor_clear_surface(h);
        h->client_cursor_mode = 2;
        h->client_cursor_client = client;
        h->client_cursor_hot_x = 0;
        h->client_cursor_hot_y = 0;
        h->client_cursor_commit_gen = 0;
        cursor_presentation_changed(h);
        return;
    }
    WmwlSurface *s = wl_resource_get_user_data(surface);
    if (s == NULL || s->host != h || s->resource == NULL) return;
    if (surface_client(s) != client) return;
    if (s->role != WM_ROLE_NONE && s->role != WM_ROLE_CURSOR) {
        wl_resource_post_error(res, WL_POINTER_ERROR_ROLE,
                               "surface already has another role");
        return;
    }
    if (s->role == WM_ROLE_NONE && (s->xdg_surface != NULL || s->layer_surface != NULL
        || s->subsurface_res != NULL || s->input_popup_role || s->xdg_toplevel != NULL
        || s->xdg_popup != NULL)) {
        wl_resource_post_error(res, WL_POINTER_ERROR_ROLE,
                               "surface already has another role");
        return;
    }
    /* This request gives the surface the cursor role even when the focus
     * gate below leaves the effective image unchanged. */
    s->role = WM_ROLE_CURSOR;
    int is_current = h->client_cursor_mode == 1 && h->client_cursor_surface == s;
    if (!focused && !is_current) return;
    h->client_cursor_mode = 1;
    h->client_cursor_client = client;
    h->client_cursor_hot_x = hot_x;
    h->client_cursor_hot_y = hot_y;
    if (h->client_cursor_surface != s) {
        cursor_set_surface_listener(h, s);
        h->client_cursor_commit_gen = (int)cursor_tree_signature(s);
    }
    cursor_presentation_changed(h);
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
    WmwlHost *h = p->host;
    struct wl_client *cl = wl_resource_get_client(res);
    relative_ptrs_pointer_gone(p);
    gestures_pointer_gone(p);
    wl_list_remove(&p->link);
    free(p);
    if (h != NULL && h->client_cursor_mode != 0 && h->client_cursor_client == cl) {
        int still_has_pointer = 0;
        WmwlPtr *q;
        wl_list_for_each(q, &h->pointer_resources, link) {
            if (wl_resource_get_client(q->resource) == cl) { still_has_pointer = 1; break; }
        }
        if (!still_has_pointer) {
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

typedef struct KbTestClient {
    WmwlHost *host;
    uint64_t handle;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_keyboard *keyboard;
    struct xdg_wm_base *xdg;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    uint32_t win;
    int enter_count;
    int keymap_count;
    char *keymap;
} KbTestClient;

static int kbt_pump(KbTestClient *c, int rounds) {
    WmwlHost *h = c->host;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
        if (wl_display_dispatch_pending(c->display) < 0) return 0;
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) return 0;
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
    return 1;
}

static void kbt_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                const char *iface, uint32_t version) {
    KbTestClient *c = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                         version < 4u ? version : 4u);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1u);
    } else if (strcmp(iface, wl_seat_interface.name) == 0) {
        uint32_t v = version < 7u ? version : 7u;
        c->seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        c->xdg = wl_registry_bind(reg, name, &xdg_wm_base_interface,
                                  version < 2u ? version : 2u);
    }
}

static void kbt_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener kbt_registry_listener = {
    .global = kbt_registry_global,
    .global_remove = kbt_registry_remove,
};

static void kbt_xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    (void)data;
    xdg_surface_ack_configure(xs, serial);
}

static const struct xdg_surface_listener kbt_xs_listener = { .configure = kbt_xs_configure };

static void kbt_tl_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                             struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void kbt_tl_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static void kbt_tl_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void kbt_tl_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}

static const struct xdg_toplevel_listener kbt_tl_listener = {
    .configure = kbt_tl_configure,
    .close = kbt_tl_close,
    .configure_bounds = kbt_tl_bounds,
    .wm_capabilities = kbt_tl_caps,
};

static void kbt_kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format,
                          int32_t fd, uint32_t size) {
    (void)kb;
    KbTestClient *c = data;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0u) {
        close(fd);
        return;
    }
    char *buf = malloc((size_t)size + 1u);
    if (buf == NULL) { close(fd); return; }
    size_t got = 0;
    while (got < (size_t)size) {
        ssize_t n = read(fd, buf + got, (size_t)size - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    buf[got] = 0;
    free(c->keymap);
    c->keymap = buf;
    c->keymap_count++;
}

static void kbt_kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                         struct wl_surface *surface, struct wl_array *keys) {
    (void)kb; (void)serial; (void)surface; (void)keys;
    ((KbTestClient *)data)->enter_count++;
}
static void kbt_kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                         struct wl_surface *surface) {
    (void)data; (void)kb; (void)serial; (void)surface;
}
static void kbt_kb_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time,
                       uint32_t key, uint32_t state) {
    (void)data; (void)kb; (void)serial; (void)time; (void)key; (void)state;
}
static void kbt_kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                             uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    (void)data; (void)kb; (void)serial; (void)a; (void)b; (void)c; (void)d;
}
static void kbt_kb_repeat(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
    (void)data; (void)kb; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener kbt_kb_listener = {
    .keymap = kbt_kb_keymap,
    .enter = kbt_kb_enter,
    .leave = kbt_kb_leave,
    .key = kbt_kb_key,
    .modifiers = kbt_kb_modifiers,
    .repeat_info = kbt_kb_repeat,
};

static int kbt_keymap_resolves(const char *keymap, xkb_keycode_t kc, xkb_keysym_t want) {
    if (keymap == NULL) return 0;
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (ctx == NULL) return 0;
    struct xkb_keymap *km = xkb_keymap_new_from_string(
        ctx, keymap, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    int ok = 0;
    if (km != NULL) {
        struct xkb_state *st = xkb_state_new(km);
        if (st != NULL) {
            ok = xkb_state_key_get_one_sym(st, kc) == want;
            xkb_state_unref(st);
        }
        xkb_keymap_unref(km);
    }
    xkb_context_unref(ctx);
    return ok;
}

static int kbt_map(KbTestClient *c) {
    if (c->compositor == NULL || c->xdg == NULL) return 0;
    c->surface = wl_compositor_create_surface(c->compositor);
    if (c->surface == NULL) return 0;
    c->xdg_surface = xdg_wm_base_get_xdg_surface(c->xdg, c->surface);
    xdg_surface_add_listener(c->xdg_surface, &kbt_xs_listener, c);
    c->toplevel = xdg_surface_get_toplevel(c->xdg_surface);
    xdg_toplevel_add_listener(c->toplevel, &kbt_tl_listener, c);
    wl_surface_commit(c->surface);
    kbt_pump(c, 6);
    WmwlEvent ev;
    for (int i = 0; i < 4096; i++) {
        if (!pop_event(c->host, &ev)) break;
        if (ev.kind == WM_EVENT_MAP_REQUEST) { c->win = ev.win; break; }
    }
    if (c->win == 0u) return 0;
    if (!wmwl_configure(c->handle, c->win, 0, 0, 200, 200)) return 0;
    if (!wmwl_map(c->handle, c->win)) return 0;
    kbt_pump(c, 6);
    if (!wmwl_focus(c->handle, c->win)) return 0;
    kbt_pump(c, 6);
    if (c->seat == NULL) return 0;
    c->keyboard = wl_seat_get_keyboard(c->seat);
    if (c->keyboard == NULL) return 0;
    wl_keyboard_add_listener(c->keyboard, &kbt_kb_listener, c);
    kbt_pump(c, 6);
    return kbt_pump(c, 2);
}

static void kbt_close(KbTestClient *c) {
    if (c->toplevel != NULL) { xdg_toplevel_destroy(c->toplevel); c->toplevel = NULL; }
    if (c->xdg_surface != NULL) { xdg_surface_destroy(c->xdg_surface); c->xdg_surface = NULL; }
    if (c->surface != NULL) { wl_surface_destroy(c->surface); c->surface = NULL; }
    if (c->keyboard != NULL) { wl_keyboard_release(c->keyboard); c->keyboard = NULL; }
    if (c->seat != NULL) { wl_seat_release(c->seat); c->seat = NULL; }
    if (c->xdg != NULL) { xdg_wm_base_destroy(c->xdg); c->xdg = NULL; }
    if (c->shm != NULL) { wl_shm_destroy(c->shm); c->shm = NULL; }
    if (c->compositor != NULL) { wl_compositor_destroy(c->compositor); c->compositor = NULL; }
    if (c->registry != NULL) { wl_registry_destroy(c->registry); c->registry = NULL; }
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(c->host->loop, 0);
        wl_display_flush_clients(c->host->display);
        wl_display_disconnect(c->display);
        c->display = NULL;
        for (int i = 0; i < 4; i++) {
            wl_event_loop_dispatch(c->host->loop, 0);
            wl_display_flush_clients(c->host->display);
        }
    }
    free(c->keymap);
    c->keymap = NULL;
}

static int kbt_apply(uint64_t handle, const char *layout, const char *variant,
                     const char *options, const char *model) {
    return wmwl_set_keyboard_layout(
        handle,
        (const uint8_t *)"evdev", 5u,
        (const uint8_t *)layout, layout != NULL ? strlen(layout) : 0u,
        (const uint8_t *)(variant != NULL ? variant : ""), variant != NULL ? strlen(variant) : 0u,
        (const uint8_t *)(options != NULL ? options : ""), options != NULL ? strlen(options) : 0u,
        (const uint8_t *)(model != NULL ? model : ""), model != NULL ? strlen(model) : 0u);
}

int32_t wmwl_test_keyboard_layout(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (kbt_apply(handle, "us", "", "", "") != 1) return 0;
    KbTestClient c;
    memset(&c, 0, sizeof c);
    c.host = h;
    c.handle = handle;
    c.display = wl_display_connect(h->socket);
    if (c.display == NULL) return 0;
    c.registry = wl_display_get_registry(c.display);
    wl_registry_add_listener(c.registry, &kbt_registry_listener, &c);
    if (!kbt_pump(&c, 6)) goto fail;
    if (!kbt_map(&c)) goto fail;
    if (c.keymap_count < 1 || c.keymap == NULL || c.enter_count < 1) goto fail;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_y) goto fail;
    if (!kbt_keymap_resolves(c.keymap, 29u, XKB_KEY_y)) goto fail;

    int before = c.keymap_count;
    if (kbt_apply(handle, "de", "", "", "") != 1) goto fail;
    if (!kbt_pump(&c, 6)) goto fail;
    if (c.keymap_count <= before) goto fail;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_z) goto fail;
    if (!kbt_keymap_resolves(c.keymap, 29u, XKB_KEY_z)) goto fail;

    before = c.keymap_count;
    if (kbt_apply(handle, "de", "", "caps:swapescape", "") != 1) goto fail;
    if (!kbt_pump(&c, 6)) goto fail;
    if (c.keymap_count <= before) goto fail;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 58u) != XKB_KEY_Escape) goto fail;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 1u) != XKB_KEY_Caps_Lock) goto fail;
    if (!kbt_keymap_resolves(c.keymap, 66u, XKB_KEY_Escape)) goto fail;

    /* Invalid layout leaves the previous keymap active and rejects. */
    if (kbt_apply(handle, "definitely_no_such_layout_xyz", "", "", "") != 0) goto fail;
    if ((xkb_keysym_t)wmwl_test_keyboard_raw_keysym(handle, 21u) != XKB_KEY_z) goto fail;

    kbt_close(&c);
    return 1;
fail:
    kbt_close(&c);
    return 0;
}
