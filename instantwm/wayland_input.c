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

uint16_t x11_mods_of(struct xkb_state *st) {
    uint16_t m = 0;
    if (st == NULL) return 0;
    if (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0) m |= 1u;
    if (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_EFFECTIVE) > 0) m |= 2u;
    if (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0) m |= 4u;
    if (xkb_state_mod_name_is_active(st, "Mod1", XKB_STATE_MODS_EFFECTIVE) > 0) m |= 8u;
    /* NumLock usually lives on Mod2; the wayland backend reports numlock_mask
     * 0, so strip it here instead (documented). */
    if (xkb_state_mod_name_is_active(st, "Mod2", XKB_STATE_MODS_EFFECTIVE) > 0
        && xkb_state_mod_name_is_active(st, XKB_MOD_NAME_NUM, XKB_STATE_MODS_EFFECTIVE) <= 0) m |= 16u;
    if (xkb_state_mod_name_is_active(st, "Mod3", XKB_STATE_MODS_EFFECTIVE) > 0) m |= 32u;
    if (xkb_state_mod_name_is_active(st, "Mod4", XKB_STATE_MODS_EFFECTIVE) > 0) m |= 64u;
    if (xkb_state_mod_name_is_active(st, "Mod5", XKB_STATE_MODS_EFFECTIVE) > 0) m |= 128u;
    return m;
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
 * popup while a popup grab is active, else the WM's focused window. */
static WmwlSurface *input_keyboard_target(WmwlHost *h) {
    if (h->session_lock != NULL) return h->lock_focus;
    if (h->popup_grab != NULL) return h->popup_grab;
    return h->focused;
}

/* Effective pointer focus, same redirection plus hit testing normally. */
static WmwlSurface *input_pointer_target(WmwlHost *h) {
    if (h->session_lock != NULL) return h->lock_focus;
    if (h->popup_grab != NULL) return h->popup_grab;
    return surface_at(h, (int32_t)h->pointer_x, (int32_t)h->pointer_y);
}

/* Send wl_keyboard/wl_pointer leave exactly once for a surface whose
 * wl_resource is about to be destroyed. The resource is still valid here;
 * clearing each device's focused pointer first means the focus updates that
 * run later in the destroy path cannot marshal leave with a NULL surface. */
void surface_focus_leave(WmwlHost *h, WmwlSurface *s) {
    if (s->resource == NULL) return;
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
    uint32_t serial = wl_display_next_serial(h->display);
    WmwlSurface *target = input_keyboard_target(h);
    wl_list_for_each(k, &h->keyboard_resources, link) {
        struct wl_client *cl = wl_resource_get_client(k->resource);
        WmwlSurface *want = NULL;
        if (target != NULL && surface_client(target) == cl) want = target;
        if (k->focused == want) continue;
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
        uint32_t serial = wl_display_next_serial(h->display);
        uint32_t time = now_ms();
        if (p->focused != want) {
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
            p->sx = h->pointer_x - (want->sx - surface_geo_x(want));
            p->sy = h->pointer_y - (want->sy - surface_geo_y(want));
            wl_pointer_send_motion(p->resource, time, wl_fixed_from_double(p->sx), wl_fixed_from_double(p->sy));
            if (wl_resource_get_version(p->resource) >= 5) wl_pointer_send_frame(p->resource);
        }
    }
}

void pointer_button_send(WmwlHost *h, uint32_t button, int pressed) {
    WmwlPtr *p;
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

void modifiers_send(WmwlHost *h) {
    WmwlKbd *k;
    uint32_t serial = wl_display_next_serial(h->display);
    wl_list_for_each(k, &h->keyboard_resources, link) {
        wl_keyboard_send_modifiers(k->resource, serial,
                                  h->mods_depressed, h->mods_latched,
                                  h->mods_locked, h->mods_group);
    }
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
    wl_list_remove(&p->link);
    free(p);
}

static void touch_release_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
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

static void seat_get_pointer(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    WmwlHost *h = wl_resource_get_user_data(res);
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
    WmwlHost *h = wl_resource_get_user_data(res);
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
    struct wl_resource *r = wl_resource_create(client, &wl_touch_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    WmwlTouch *t = calloc(1, sizeof *t);
    if (t == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    t->resource = r;
    wl_list_insert(&g_host.touch_resources, &t->link);
    wl_resource_set_implementation(r, &touch_impl, t, touch_resource_destroy);
    /* No touch capability is advertised; the object is accepted but silent
     * until one exists (then lock transitions cancel its sequences). */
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
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &wl_seat_interface, version, id);
    if (res == NULL) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &seat_impl, &g_host, NULL);
    wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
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
