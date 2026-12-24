/*
 * wayland_text_input.c - zwp_text_input_manager_v3 + zwp_input_method_manager_v2.
 *
 * Text-input focus follows the seat keyboard focus (enter/leave). Client
 * state is double-buffered: enable/disable, surrounding text, change cause,
 * content type and cursor rectangle are committed on commit, and the done
 * serial equals the number of commit requests seen by that object. The
 * focused enabled text input drives the single input-method object per seat
 * (activate/deactivate + state events ending in done). Input-method requests
 * (commit_string, set_preedit_string, delete_surrounding_text) are applied on
 * commit(serial) with the serial equal to the number of done events issued so
 * far, then forwarded to the active text input before another done.
 *
 * Popup surfaces get the input_popup role (conflicting roles are a protocol
 * error) and receive text_input_rectangle; keyboard grabs receive keymap,
 * modifiers, repeat info and key events while grabbed.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "input-method-unstable-v2-server-protocol.h"

#define TI_TEXT_MAX 1024

typedef struct TiRes {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_client *client;
    /* Surface currently entered, or NULL. Stored as a pointer rather than a
     * numeric id: roleless surfaces have id 0 (the old "no enter" sentinel),
     * so a destroyed roleless surface matched every idle text input and sent
     * leave with a different client's surface - libwayland then killed that
     * client's connection (kitty's EGL init failed mid-roundtrip). */
    WmwlSurface *entered;
    uint32_t commit_count;
    int enabled;
    int pending_enable, pending_disable;
    int pending_set_surrounding;
    char pending_surrounding[TI_TEXT_MAX];
    uint32_t pending_cursor, pending_anchor;
    uint32_t pending_cause;
    uint32_t pending_hint, pending_purpose;
    int pending_rect;
    int32_t pending_rx, pending_ry, pending_rw, pending_rh;
    char surrounding[TI_TEXT_MAX];
    uint32_t cursor, anchor;
    uint32_t cause;
    uint32_t hint, purpose;
    int has_rect;
    int32_t rx, ry, rw, rh;
    int last_preedit_len;
} TiRes;

typedef struct ImRes {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_client *client;
    int unavailable;
    int active;
    TiRes *active_ti;
    uint32_t done_count;
    int has_commit_string;
    char commit_string[TI_TEXT_MAX];
    int has_preedit;
    char preedit_text[TI_TEXT_MAX];
    int32_t preedit_begin, preedit_end;
    int has_delete;
    uint32_t del_before, del_after;
    struct wl_list popups;
    struct wl_resource *keyboard_grab;
} ImRes;

/* One input-method popup surface. `surface` is the client's wl_surface
 * (owned by the wl_surface resource; cleared on either side's destroy) and
 * `im` is cleared when the input method goes away. */
typedef struct TiPopup {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_client *client;
    ImRes *im;
    WmwlSurface *surface;
} TiPopup;

typedef struct TextState {
    WmwlHost *host;
    int ready;
    struct wl_list inputs;
    struct wl_list ims;
    ImRes *primary_im;
    TiRes *active_ti;
    struct wl_resource *grab_res;
    ImRes *grab_im;
} TextState;

static TextState g_text;
static const struct zwp_text_input_v3_interface text_input_impl;
static const struct zwp_input_method_v2_interface input_method_impl;
static const struct zwp_input_popup_surface_v2_interface popup_impl;
static const struct zwp_input_method_keyboard_grab_v2_interface grab_impl;

/* --- helpers -------------------------------------------------------------- */

static void ti_clear_state(TiRes *ti) {
    memset(ti->pending_surrounding, 0, sizeof ti->pending_surrounding);
    memset(ti->surrounding, 0, sizeof ti->surrounding);
    ti->pending_cursor = ti->pending_anchor = 0;
    ti->cursor = ti->anchor = 0;
    ti->pending_cause = ti->cause = 0;
    ti->pending_hint = ti->pending_purpose = 0;
    ti->hint = ti->purpose = 0;
    ti->pending_rect = 0;
    ti->has_rect = 0;
    ti->pending_rx = ti->pending_ry = ti->pending_rw = ti->pending_rh = 0;
    ti->rx = ti->ry = ti->rw = ti->rh = 0;
    ti->pending_set_surrounding = 0;
    ti->last_preedit_len = 0;
}

static void ti_clear_pending(TiRes *ti) {
    ti->pending_enable = 0;
    ti->pending_disable = 0;
    ti->pending_set_surrounding = 0;
    memset(ti->pending_surrounding, 0, sizeof ti->pending_surrounding);
    ti->pending_cursor = ti->pending_anchor = 0;
    ti->pending_cause = 0;
    ti->pending_hint = ti->pending_purpose = 0;
    ti->pending_rect = 0;
    ti->pending_rx = ti->pending_ry = ti->pending_rw = ti->pending_rh = 0;
}

static void im_clear_pending(ImRes *im) {
    im->has_commit_string = 0;
    memset(im->commit_string, 0, sizeof im->commit_string);
    im->has_preedit = 0;
    memset(im->preedit_text, 0, sizeof im->preedit_text);
    im->preedit_begin = im->preedit_end = 0;
    im->has_delete = 0;
    im->del_before = im->del_after = 0;
}

static void popup_unlist(WmwlHost *h, WmwlSurface *s) {
    if (h == NULL || s == NULL) return;
    if (!wl_list_empty(&s->link_popup)) {
        wl_list_remove(&s->link_popup);
        wl_list_init(&s->link_popup);
        mark_dirty(h);
    }
}

/* Keep an input-method popup surface mapped at the active text input's
 * cursor rectangle. The popup is visible iff the input method is active and
 * the text input still has a focused surface; it sits in the normal popup
 * list (above toplevels, below top layers/bars). */
static void popup_sync_one(TiPopup *p) {
    if (p == NULL) return;
    WmwlHost *h = g_text.host != NULL ? g_text.host : &g_host;
    WmwlSurface *s = p->surface;
    ImRes *im = p->im;
    if (s == NULL || h == NULL) return;
    TiRes *ti = (im != NULL && im->active) ? im->active_ti : NULL;
    WmwlSurface *parent = (ti != NULL) ? ti->entered : NULL;
    int32_t w = (s->buffer != NULL) ? surface_logical_w(s) : 0;
    int32_t ht = (s->buffer != NULL) ? surface_logical_h(s) : 0;
    if (parent == NULL || w <= 0 || ht <= 0) {
        popup_unlist(h, s);
        s->popup_parent = NULL;
        mark_dirty(h);
        return;
    }
    s->popup_parent = parent;
    s->sw = w;
    s->sh = ht;
    int32_t parent_ox = parent->sx - surface_geo_x(parent);
    int32_t parent_oy = parent->sy - surface_geo_y(parent);
    int32_t rx = (ti->has_rect) ? ti->rx : 0;
    int32_t ry = (ti->has_rect) ? ti->ry : 0;
    s->sx = parent_ox + rx;
    s->sy = parent_oy + ry;
    if (wl_list_empty(&s->link_popup)) wl_list_insert(h->popups.prev, &s->link_popup);
    mark_dirty(h);
}

static void im_sync_popups(ImRes *im) {
    if (im == NULL) return;
    TiPopup *p;
    wl_list_for_each(p, &im->popups, link) popup_sync_one(p);
}

static void popup_send_rect(TiPopup *p, TiRes *ti) {
    if (p == NULL || p->resource == NULL || ti == NULL || !ti->has_rect) return;
    zwp_input_popup_surface_v2_send_text_input_rectangle(p->resource, ti->rx, ti->ry,
                                                         ti->rw, ti->rh);
    popup_sync_one(p);
}

static void im_send_popup_rects(ImRes *im, TiRes *ti) {
    if (im == NULL) return;
    TiPopup *p;
    wl_list_for_each(p, &im->popups, link) popup_send_rect(p, ti);
}

static void im_deactivate_for(TiRes *ti);

/* text-input enter/leave carry a wl_surface argument, and libwayland-server
 * poisons the whole client when an event references another client's object.
 * Only ever address a text input with a surface belonging to its own client. */
static void ti_send_leave(TiRes *ti, WmwlSurface *surface) {
    if (ti == NULL || ti->resource == NULL || surface == NULL || surface->resource == NULL) return;
    if (wl_resource_get_client(ti->resource) != wl_resource_get_client(surface->resource)) return;
    zwp_text_input_v3_send_leave(ti->resource, surface->resource);
}

static void im_send_state(TiRes *ti, int activate) {
    ImRes *im = g_text.primary_im;
    if (ti == NULL || im == NULL || im->resource == NULL || im->unavailable) return;
    if (activate || !im->active || im->active_ti != ti) {
        im->active = 1;
        im->active_ti = ti;
        im_clear_pending(im);
        zwp_input_method_v2_send_activate(im->resource);
    }
    zwp_input_method_v2_send_surrounding_text(im->resource, ti->surrounding,
                                              ti->cursor, ti->anchor);
    zwp_input_method_v2_send_text_change_cause(im->resource, ti->cause);
    zwp_input_method_v2_send_content_type(im->resource, ti->hint, ti->purpose);
    zwp_input_method_v2_send_done(im->resource);
    im->done_count++;
    im_sync_popups(im);
    im_send_popup_rects(im, ti);
}

static void im_deactivate_for(TiRes *ti) {
    ImRes *im = g_text.primary_im;
    if (im == NULL || im->resource == NULL || im->unavailable) return;
    if (!im->active || im->active_ti != ti) return;
    im->active = 0;
    im->active_ti = NULL;
    im_clear_pending(im);
    zwp_input_method_v2_send_deactivate(im->resource);
    zwp_input_method_v2_send_done(im->resource);
    im->done_count++;
    im_sync_popups(im);
}

/* --- text input requests ------------------------------------------------- */

static void ti_resource_destroy(struct wl_resource *res) {
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL) return;
    if (g_text.active_ti == ti) {
        im_deactivate_for(ti);
        g_text.active_ti = NULL;
    }
    wl_list_remove(&ti->link);
    free(ti);
}

static void ti_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void ti_enable_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL || ti->entered == NULL) return;
    ti_clear_pending(ti);
    ti->pending_enable = 1;
    ti->pending_disable = 0;
}

static void ti_disable_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL || ti->entered == NULL) return;
    ti_clear_pending(ti);
    ti->pending_disable = 1;
    ti->pending_enable = 0;
}

static void ti_set_surrounding_req(struct wl_client *client, struct wl_resource *res,
                                   const char *text, int32_t cursor, int32_t anchor) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL || ti->entered == NULL) return;
    if (text != NULL) {
        size_t n = strlen(text);
        if (n >= sizeof ti->pending_surrounding) n = sizeof ti->pending_surrounding - 1u;
        memcpy(ti->pending_surrounding, text, n);
        ti->pending_surrounding[n] = 0;
    } else {
        ti->pending_surrounding[0] = 0;
    }
    ti->pending_cursor = cursor < 0 ? 0u : (uint32_t)cursor;
    ti->pending_anchor = anchor < 0 ? 0u : (uint32_t)anchor;
    ti->pending_set_surrounding = 1;
}

static void ti_set_change_cause_req(struct wl_client *client, struct wl_resource *res,
                                    uint32_t cause) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL || ti->entered == NULL) return;
    ti->pending_cause = cause;
}

static void ti_set_content_type_req(struct wl_client *client, struct wl_resource *res,
                                    uint32_t hint, uint32_t purpose) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL || ti->entered == NULL) return;
    ti->pending_hint = hint;
    ti->pending_purpose = purpose;
}

static void ti_set_cursor_rectangle_req(struct wl_client *client, struct wl_resource *res,
                                        int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL || ti->entered == NULL) return;
    ti->pending_rect = 1;
    ti->pending_rx = x; ti->pending_ry = y;
    ti->pending_rw = width; ti->pending_rh = height;
}

static void ti_commit_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL || ti->entered == NULL) return;
    ti->commit_count++;
    int just_enabled = 0;
    if (ti->pending_enable) {
        ti->pending_enable = 0;
        if (g_text.active_ti == NULL || g_text.active_ti == ti) {
            if (!ti->enabled) just_enabled = 1;
            ti->enabled = 1;
            g_text.active_ti = ti;
        } else {
            ti->enabled = 0;
        }
    }
    if (ti->pending_disable) {
        ti->pending_disable = 0;
        if (ti->enabled) {
            ti->enabled = 0;
            if (g_text.active_ti == ti) {
                im_deactivate_for(ti);
                g_text.active_ti = NULL;
            }
        }
        ti_clear_state(ti);
    }
    ti->pending_disable = 0;
    if (ti->enabled) {
        if (ti->pending_set_surrounding) {
            memcpy(ti->surrounding, ti->pending_surrounding, sizeof ti->surrounding);
            ti->cursor = ti->pending_cursor;
            ti->anchor = ti->pending_anchor;
            ti->pending_set_surrounding = 0;
        }
        ti->cause = ti->pending_cause;
        ti->hint = ti->pending_hint;
        ti->purpose = ti->pending_purpose;
        if (ti->pending_rect) {
            ti->has_rect = 1;
            ti->rx = ti->pending_rx; ti->ry = ti->pending_ry;
            ti->rw = ti->pending_rw; ti->rh = ti->pending_rh;
        }
        if (g_text.active_ti == ti)
            im_send_state(ti, just_enabled);
    }
    if (ti->resource != NULL)
        zwp_text_input_v3_send_done(ti->resource, ti->commit_count);
}

static const struct zwp_text_input_v3_interface text_input_impl = {
    .destroy = ti_destroy_req,
    .enable = ti_enable_req,
    .disable = ti_disable_req,
    .set_surrounding_text = ti_set_surrounding_req,
    .set_text_change_cause = ti_set_change_cause_req,
    .set_content_type = ti_set_content_type_req,
    .set_cursor_rectangle = ti_set_cursor_rectangle_req,
    .commit = ti_commit_req,
};

static void text_input_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void text_input_manager_get(struct wl_client *client, struct wl_resource *res,
                                   uint32_t id, struct wl_resource *seat) {
    (void)seat;
    struct wl_resource *r = wl_resource_create(client, &zwp_text_input_v3_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    TiRes *ti = calloc(1, sizeof *ti);
    if (ti == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    ti->resource = r;
    ti->client = client;
    wl_list_insert(&g_text.inputs, &ti->link);
    wl_resource_set_implementation(r, &text_input_impl, ti, ti_resource_destroy);
    WmwlHost *h = g_text.host != NULL ? g_text.host : &g_host;
    text_input_focus_update(h, input_keyboard_target(h));
}

static const struct zwp_text_input_manager_v3_interface text_input_manager_impl = {
    .destroy = text_input_manager_destroy_req,
    .get_text_input = text_input_manager_get,
};

static void text_input_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &zwp_text_input_manager_v3_interface,
                                                 version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &text_input_manager_impl, NULL, NULL);
}

/* --- input method: popup + keyboard grab --------------------------------- */

static void popup_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void popup_resource_destroy(struct wl_resource *res) {
    TiPopup *p = wl_resource_get_user_data(res);
    if (p == NULL) return;
    WmwlHost *h = g_text.host != NULL ? g_text.host : &g_host;
    WmwlSurface *s = p->surface;
    if (s != NULL && s->input_popup_role) {
        popup_unlist(h, s);
        s->input_popup_role = 0;
        if (s->role == WM_ROLE_POPUP) s->role = WM_ROLE_NONE;
        s->popup_parent = NULL;
        mark_dirty(h);
    }
    wl_list_remove(&p->link);
    free(p);
}

static const struct zwp_input_popup_surface_v2_interface popup_impl = {
    .destroy = popup_destroy_req,
};

static void grab_resource_destroy(struct wl_resource *res) {
    ImRes *im = wl_resource_get_user_data(res);
    if (im != NULL && im->keyboard_grab == res) im->keyboard_grab = NULL;
    if (g_text.grab_res == res) {
        g_text.grab_res = NULL;
        g_text.grab_im = NULL;
    }
}

static void grab_release_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zwp_input_method_keyboard_grab_v2_interface grab_impl = {
    .release = grab_release_req,
};

static void grab_send_keymap(WmwlHost *h, struct wl_resource *grab) {
    if (h == NULL || grab == NULL || h->keymap_str == NULL || h->keymap_size == 0) return;
    int fd = memfd_create("instantwm-im-keymap", MFD_CLOEXEC);
    if (fd < 0) return;
    if (ftruncate(fd, (off_t)h->keymap_size) != 0) { close(fd); return; }
    void *p = mmap(NULL, h->keymap_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { close(fd); return; }
    memcpy(p, h->keymap_str, h->keymap_size);
    munmap(p, h->keymap_size);
    zwp_input_method_keyboard_grab_v2_send_keymap(grab, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                                  fd, (uint32_t)h->keymap_size);
    close(fd);
}

static void grab_send_modifiers(WmwlHost *h, struct wl_resource *grab) {
    uint32_t serial = wl_display_next_serial(h->display);
    zwp_input_method_keyboard_grab_v2_send_modifiers(grab, serial,
        h->mods_depressed, h->mods_latched, h->mods_locked, h->mods_group);
}

static void popup_create(ImRes *im, uint32_t id, struct wl_resource *surface) {
    struct wl_client *client = im->client;
    WmwlSurface *s = surface != NULL ? wl_resource_get_user_data(surface) : NULL;
    if (s != NULL && (s->role != WM_ROLE_NONE || s->input_popup_role
                      || surface_client(s) != client)) {
        wl_resource_post_error(im->resource, ZWP_INPUT_METHOD_V2_ERROR_ROLE,
                               "surface already has a role");
        return;
    }
    struct wl_resource *r = wl_resource_create(client, &zwp_input_popup_surface_v2_interface,
                                              1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    TiPopup *p = calloc(1, sizeof *p);
    if (p == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    p->resource = r;
    p->client = client;
    p->im = im;
    p->surface = s;
    if (s != NULL) {
        WmwlHost *h = g_text.host != NULL ? g_text.host : &g_host;
        s->input_popup_role = 1;
        s->role = WM_ROLE_POPUP;
        if (s->id == 0u) s->id = h->next_win++;
        s->popup_parent = NULL;
        s->popup_configured = 0;
    }
    wl_list_insert(&im->popups, &p->link);
    wl_resource_set_implementation(r, &popup_impl, p, popup_resource_destroy);
    popup_sync_one(p);
    if (im->active && g_text.active_ti != NULL && g_text.active_ti->has_rect)
        popup_send_rect(p, g_text.active_ti);
}

static void im_grab_keyboard(ImRes *im, uint32_t id) {
    struct wl_client *client = im->client;
    if (im->keyboard_grab != NULL) {
        struct wl_resource *old = im->keyboard_grab;
        im->keyboard_grab = NULL;
        wl_resource_destroy(old);
    }
    struct wl_resource *r = wl_resource_create(client, &zwp_input_method_keyboard_grab_v2_interface,
                                              1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &grab_impl, im, grab_resource_destroy);
    im->keyboard_grab = r;
    g_text.grab_res = r;
    g_text.grab_im = im;
    WmwlHost *h = g_text.host != NULL ? g_text.host : &g_host;
    grab_send_keymap(h, r);
    grab_send_modifiers(h, r);
    zwp_input_method_keyboard_grab_v2_send_repeat_info(r, h->repeat_rate, h->repeat_delay);
}

int im_keyboard_grab_active(WmwlHost *h) {
    (void)h;
    return g_text.grab_res != NULL;
}

void im_keyboard_grab_key(WmwlHost *h, uint32_t evdev, int pressed, uint32_t time) {
    if (h == NULL || g_text.grab_res == NULL) return;
    uint32_t serial = wl_display_next_serial(h->display);
    zwp_input_method_keyboard_grab_v2_send_key(g_text.grab_res, serial, time, evdev,
        pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
}

void im_keyboard_grab_modifiers(WmwlHost *h) {
    if (h == NULL || g_text.grab_res == NULL) return;
    grab_send_modifiers(h, g_text.grab_res);
}

void im_keyboard_grab_keymap(WmwlHost *h) {
    if (h == NULL || g_text.grab_res == NULL) return;
    grab_send_keymap(h, g_text.grab_res);
}

/* --- input method requests/state ---------------------------------------- */

static void im_resource_destroy(struct wl_resource *res) {
    ImRes *im = wl_resource_get_user_data(res);
    if (im == NULL) return;
    if (g_text.primary_im == im) g_text.primary_im = NULL;
    if (g_text.grab_im == im) {
        g_text.grab_im = NULL;
        g_text.grab_res = NULL;
    }
    TiPopup *p, *tmp;
    wl_list_for_each_safe(p, tmp, &im->popups, link) {
        struct wl_resource *pr = p->resource;
        p->resource = NULL;
        p->im = NULL;
        if (pr != NULL) wl_resource_destroy(pr);
    }
    if (im->keyboard_grab != NULL) {
        struct wl_resource *gr = im->keyboard_grab;
        im->keyboard_grab = NULL;
        wl_resource_destroy(gr);
    }
    wl_list_remove(&im->link);
    free(im);
}

static void im_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void im_commit_string_req(struct wl_client *client, struct wl_resource *res,
                                 const char *text) {
    (void)client;
    ImRes *im = wl_resource_get_user_data(res);
    if (im == NULL) return;
    if (text != NULL) {
        size_t n = strlen(text);
        if (n >= sizeof im->commit_string) n = sizeof im->commit_string - 1u;
        memcpy(im->commit_string, text, n);
        im->commit_string[n] = 0;
    } else {
        im->commit_string[0] = 0;
    }
    im->has_commit_string = 1;
}

static void im_preedit_req(struct wl_client *client, struct wl_resource *res,
                           const char *text, int32_t cursor_begin, int32_t cursor_end) {
    (void)client;
    ImRes *im = wl_resource_get_user_data(res);
    if (im == NULL) return;
    if (text != NULL) {
        size_t n = strlen(text);
        if (n >= sizeof im->preedit_text) n = sizeof im->preedit_text - 1u;
        memcpy(im->preedit_text, text, n);
        im->preedit_text[n] = 0;
    } else {
        im->preedit_text[0] = 0;
    }
    im->preedit_begin = cursor_begin;
    im->preedit_end = cursor_end;
    im->has_preedit = 1;
}

static void im_delete_req(struct wl_client *client, struct wl_resource *res,
                          uint32_t before_length, uint32_t after_length) {
    (void)client;
    ImRes *im = wl_resource_get_user_data(res);
    if (im == NULL) return;
    im->del_before = before_length;
    im->del_after = after_length;
    im->has_delete = 1;
}

static void im_commit_req(struct wl_client *client, struct wl_resource *res, uint32_t serial) {
    (void)client;
    ImRes *im = wl_resource_get_user_data(res);
    if (im == NULL) return;
    if (serial != im->done_count) {
        im_clear_pending(im);
        return;
    }
    TiRes *ti = g_text.active_ti;
    if (ti != NULL && ti->enabled && ti->entered != NULL && ti->resource != NULL) {
        if (im->has_preedit || ti->last_preedit_len > 0) {
            if (im->has_preedit)
                zwp_text_input_v3_send_preedit_string(ti->resource, im->preedit_text,
                                                      im->preedit_begin, im->preedit_end);
            else
                zwp_text_input_v3_send_preedit_string(ti->resource, "", 0, 0);
            ti->last_preedit_len = im->has_preedit ? (int)strlen(im->preedit_text) : 0;
        }
        if (im->has_commit_string)
            zwp_text_input_v3_send_commit_string(ti->resource, im->commit_string);
        if (im->has_delete)
            zwp_text_input_v3_send_delete_surrounding_text(ti->resource, im->del_before,
                                                           im->del_after);
        zwp_text_input_v3_send_done(ti->resource, ti->commit_count);
    }
    im_clear_pending(im);
}

static void im_get_popup_req(struct wl_client *client, struct wl_resource *res, uint32_t id,
                             struct wl_resource *surface) {
    (void)client;
    ImRes *im = wl_resource_get_user_data(res);
    if (im == NULL) return;
    popup_create(im, id, surface);
}

static void im_grab_keyboard_req(struct wl_client *client, struct wl_resource *res, uint32_t keyboard) {
    (void)client;
    ImRes *im = wl_resource_get_user_data(res);
    if (im == NULL) return;
    im_grab_keyboard(im, keyboard);
}

static const struct zwp_input_method_v2_interface input_method_impl = {
    .commit_string = im_commit_string_req,
    .set_preedit_string = im_preedit_req,
    .delete_surrounding_text = im_delete_req,
    .commit = im_commit_req,
    .get_input_popup_surface = im_get_popup_req,
    .grab_keyboard = im_grab_keyboard_req,
    .destroy = im_destroy_req,
};

static void input_method_manager_get(struct wl_client *client, struct wl_resource *res,
                                     struct wl_resource *seat, uint32_t id) {
    (void)res;
    (void)seat;
    struct wl_resource *r = wl_resource_create(client, &zwp_input_method_v2_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    ImRes *im = calloc(1, sizeof *im);
    if (im == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    im->resource = r;
    im->client = client;
    wl_list_init(&im->popups);
    wl_list_insert(&g_text.ims, &im->link);
    wl_resource_set_implementation(r, &input_method_impl, im, im_resource_destroy);
    if (g_text.primary_im != NULL) {
        im->unavailable = 1;
        zwp_input_method_v2_send_unavailable(r);
        return;
    }
    g_text.primary_im = im;
    if (g_text.active_ti != NULL && g_text.active_ti->enabled)
        im_send_state(g_text.active_ti, 1);
}

static void input_method_manager_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct zwp_input_method_manager_v2_interface input_method_manager_impl = {
    .get_input_method = input_method_manager_get,
    .destroy = input_method_manager_destroy_req,
};

static void input_method_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &zwp_input_method_manager_v2_interface,
                                                 version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &input_method_manager_impl, NULL, NULL);
}

/* --- focus hooks --------------------------------------------------------- */

void text_input_focus_update(WmwlHost *h, WmwlSurface *target) {
    (void)h;
    if (!g_text.ready) return;
    TiRes *ti;
    wl_list_for_each(ti, &g_text.inputs, link) {
        WmwlSurface *want = NULL;
        if (target != NULL && target->resource != NULL && surface_client(target) == ti->client)
            want = target;
        if (ti->entered == want) continue;
        if (ti->entered != NULL) {
            ti_send_leave(ti, ti->entered);
            if (ti->enabled && g_text.active_ti == ti) {
                im_deactivate_for(ti);
                g_text.active_ti = NULL;
            }
            ti->enabled = 0;
            ti_clear_pending(ti);
            ti_clear_state(ti);
            ti->entered = NULL;
        }
        if (want != NULL && ti->resource != NULL) {
            zwp_text_input_v3_send_enter(ti->resource, want->resource);
            ti->entered = want;
            ti_clear_pending(ti);
            ti_clear_state(ti);
        }
    }
}

void text_input_surface_gone(WmwlHost *h, WmwlSurface *s) {
    (void)h;
    if (!g_text.ready || s == NULL) return;
    TiRes *ti;
    wl_list_for_each(ti, &g_text.inputs, link) {
        if (ti->entered != s) continue;
        if (ti->enabled && g_text.active_ti == ti) {
            im_deactivate_for(ti);
            g_text.active_ti = NULL;
        }
        ti_send_leave(ti, s);
        ti->enabled = 0;
        ti->entered = NULL;
        ti_clear_pending(ti);
        ti_clear_state(ti);
    }
    ImRes *im;
    wl_list_for_each(im, &g_text.ims, link) {
        TiPopup *p;
        wl_list_for_each(p, &im->popups, link) {
            if (p->surface == s) {
                p->surface = NULL;
                if (s->input_popup_role) s->input_popup_role = 0;
                if (s->role == WM_ROLE_POPUP) s->role = WM_ROLE_NONE;
                s->popup_parent = NULL;
            }
        }
    }
    if (s->input_popup_role) s->input_popup_role = 0;
    if (s->role == WM_ROLE_POPUP && s->xdg_popup == NULL) s->role = WM_ROLE_NONE;
}

/* Re-position every input-method popup (parent surface moved/resized). */
void text_input_popups_reposition(WmwlHost *h) {
    (void)h;
    if (!g_text.ready) return;
    ImRes *im;
    wl_list_for_each(im, &g_text.ims, link) im_sync_popups(im);
}

/* Called from wl_surface.commit for a surface whose role is input_popup. */
void text_input_popup_sync_surface(WmwlHost *h, WmwlSurface *s) {
    (void)h;
    if (!g_text.ready || s == NULL) return;
    int found = 0;
    ImRes *im;
    wl_list_for_each(im, &g_text.ims, link) {
        TiPopup *p;
        wl_list_for_each(p, &im->popups, link) {
            if (p->surface == s) { popup_sync_one(p); found = 1; }
        }
    }
    if (!found && s->input_popup_role)
        popup_unlist(g_text.host != NULL ? g_text.host : &g_host, s);
}

/* --- registration / teardown --------------------------------------------- */

void text_input_register(WmwlHost *h) {
    memset(&g_text, 0, sizeof g_text);
    wl_list_init(&g_text.inputs);
    wl_list_init(&g_text.ims);
    g_text.host = h;
    g_text.ready = 1;
    wl_global_create(h->display, &zwp_text_input_manager_v3_interface, 1, h, text_input_bind);
    wl_global_create(h->display, &zwp_input_method_manager_v2_interface, 1, h, input_method_bind);
}

void text_input_teardown(WmwlHost *h) {
    (void)h;
    TiRes *ti, *ttmp;
    wl_list_for_each_safe(ti, ttmp, &g_text.inputs, link) {
        wl_list_remove(&ti->link);
        free(ti);
    }
    ImRes *im, *itmp;
    wl_list_for_each_safe(im, itmp, &g_text.ims, link) {
        TiPopup *p, *ptmp;
        wl_list_for_each_safe(p, ptmp, &im->popups, link) {
            wl_list_remove(&p->link);
            free(p);
        }
        wl_list_remove(&im->link);
        free(im);
    }
    wl_list_init(&g_text.inputs);
    wl_list_init(&g_text.ims);
    g_text.primary_im = NULL;
    g_text.active_ti = NULL;
    g_text.grab_res = NULL;
    g_text.grab_im = NULL;
    g_text.ready = 0;
    g_text.host = NULL;
}
