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
 *
 * Policy state and transitions live in backend/text_input.blood. This host
 * keeps live wl_resource/wl_client/WmwlSurface pointers, wl_lists, string
 * bytes, keymap fds, event sends and actual popup surface geometry updates.
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include <stddef.h>
#include <stdint.h>
#include <poll.h>

#include "input-method-unstable-v2-server-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "input-method-unstable-v2-client-protocol.h"

#define TI_TEXT_MAX 1024

/* Keep in sync with backend/text_input.blood. */
#define TEXT_INPUT_ACT_NONE 0u
#define TEXT_INPUT_ACT_SEND_DONE (1u << 0)
#define TEXT_INPUT_ACT_LATCH_SURROUNDING (1u << 1)
#define TEXT_INPUT_ACT_CLEAR_PENDING_TEXT (1u << 2)
#define TEXT_INPUT_ACT_CLEAR_LATCHED_TEXT (1u << 3)
#define TEXT_INPUT_ACT_SEND_LEAVE (1u << 4)
#define TEXT_INPUT_ACT_SEND_ENTER (1u << 5)
#define TEXT_INPUT_ACT_IM_ACTIVATE (1u << 6)
#define TEXT_INPUT_ACT_IM_STATE (1u << 7)
#define TEXT_INPUT_ACT_IM_DEACTIVATE (1u << 8)
#define TEXT_INPUT_ACT_IM_CLEAR_PENDING_TEXT (1u << 9)
#define TEXT_INPUT_ACT_IM_UNAVAILABLE (1u << 10)
#define TEXT_INPUT_ACT_SEND_PREEDIT (1u << 11)
#define TEXT_INPUT_ACT_SEND_PREEDIT_CLEAR (1u << 12)
#define TEXT_INPUT_ACT_SEND_COMMIT (1u << 13)
#define TEXT_INPUT_ACT_SEND_DELETE (1u << 14)
#define TEXT_INPUT_ACT_SEND_KEYMAP (1u << 15)
#define TEXT_INPUT_ACT_SEND_MODIFIERS (1u << 16)
#define TEXT_INPUT_ACT_SEND_REPEAT (1u << 17)
#define TEXT_INPUT_ACT_DESTROY_OLD_GRAB (1u << 18)
#define TEXT_INPUT_REQ_ACCEPT 1u
#define TEXT_INPUT_REQ_CLEAR_PENDING_TEXT 2u
#define TEXT_POPUP_ROLE_ERROR 1u

typedef struct TextInputTiState {
    uint64_t entered;
    uint32_t enabled;
    uint32_t commit_count;
    uint32_t pending_enable;
    uint32_t pending_disable;
    uint32_t pending_set_surrounding;
    uint32_t pending_cursor;
    uint32_t pending_anchor;
    uint32_t pending_cause;
    uint32_t pending_hint;
    uint32_t pending_purpose;
    uint32_t pending_rect;
    int32_t pending_rx;
    int32_t pending_ry;
    int32_t pending_rw;
    int32_t pending_rh;
    uint32_t cursor;
    uint32_t anchor;
    uint32_t cause;
    uint32_t hint;
    uint32_t purpose;
    uint32_t has_rect;
    int32_t rx;
    int32_t ry;
    int32_t rw;
    int32_t rh;
    uint32_t last_preedit_len;
} TextInputTiState;

typedef struct TextInputImState {
    uint64_t active_ti;
    uint64_t keyboard_grab;
    uint32_t unavailable;
    uint32_t active;
    uint32_t done_count;
    uint32_t has_commit_string;
    uint32_t commit_len;
    uint32_t has_preedit;
    int32_t preedit_begin;
    int32_t preedit_end;
    uint32_t preedit_len;
    uint32_t has_delete;
    uint32_t del_before;
    uint32_t del_after;
} TextInputImState;

typedef struct TextInputCoreState {
    uint64_t active_ti;
    uint64_t primary_im;
    uint64_t grab_res;
    uint64_t grab_im;
} TextInputCoreState;

typedef struct TextPopupPlacement {
    uint32_t visible;
    int32_t x;
    int32_t y;
} TextPopupPlacement;

typedef struct TextPopupRect {
    uint32_t valid;
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
} TextPopupRect;

_Static_assert(sizeof(TextInputTiState) == 112, "TextInputTiState layout");
_Static_assert(offsetof(TextInputTiState, last_preedit_len) == 108,
               "TextInputTiState last_preedit_len offset");
_Static_assert(sizeof(TextInputImState) == 64, "TextInputImState layout");
_Static_assert(sizeof(TextInputCoreState) == 32, "TextInputCoreState layout");
_Static_assert(sizeof(TextPopupPlacement) == 12, "TextPopupPlacement layout");
_Static_assert(sizeof(TextPopupRect) == 20, "TextPopupRect layout");

extern uint32_t wmwl_text_input_ti_enable(TextInputTiState *state);
extern uint32_t wmwl_text_input_ti_disable(TextInputTiState *state);
extern uint32_t wmwl_text_input_ti_set_surrounding(TextInputTiState *state,
                                                   int32_t cursor, int32_t anchor);
extern uint32_t wmwl_text_input_ti_set_cause(TextInputTiState *state, uint32_t cause);
extern uint32_t wmwl_text_input_ti_set_content_type(TextInputTiState *state,
                                                    uint32_t hint, uint32_t purpose);
extern uint32_t wmwl_text_input_ti_set_rect(TextInputTiState *state, int32_t x,
                                            int32_t y, int32_t width, int32_t height);
extern uint32_t wmwl_text_input_ti_commit(TextInputCoreState *core,
                                          TextInputTiState *ti,
                                          TextInputImState *im, uint64_t ti_token);
extern uint32_t wmwl_text_input_ti_focus(TextInputCoreState *core,
                                         TextInputTiState *ti,
                                         TextInputImState *im, uint64_t ti_token,
                                         uint64_t want_surface);
extern uint32_t wmwl_text_input_ti_surface_gone(TextInputCoreState *core,
                                                TextInputTiState *ti,
                                                TextInputImState *im,
                                                uint64_t ti_token,
                                                uint64_t surface_token);
extern uint32_t wmwl_text_input_ti_destroy(TextInputCoreState *core,
                                           TextInputImState *im, uint64_t ti_token);
extern uint32_t wmwl_text_input_im_acquire(TextInputCoreState *core,
                                           TextInputImState *im, uint64_t im_token,
                                           uint64_t active_ti_token,
                                           uint32_t active_ti_enabled);
extern uint32_t wmwl_text_input_im_commit_string(TextInputImState *state, uint32_t len);
extern uint32_t wmwl_text_input_im_set_preedit(TextInputImState *state, uint32_t len,
                                               int32_t begin, int32_t end);
extern uint32_t wmwl_text_input_im_delete(TextInputImState *state, uint32_t before,
                                          uint32_t after);
extern uint32_t wmwl_text_input_im_commit(const TextInputCoreState *core,
                                          TextInputImState *im, TextInputTiState *ti,
                                          uint64_t ti_token, uint32_t serial);
extern uint32_t wmwl_text_input_im_destroy(TextInputCoreState *core,
                                           TextInputImState *im, uint64_t im_token);
extern uint32_t wmwl_text_input_im_grab(TextInputCoreState *core, TextInputImState *im,
                                        uint64_t im_token, uint64_t new_grab_token);
extern uint32_t wmwl_text_input_grab_destroy(TextInputCoreState *core,
                                             TextInputImState *im, uint64_t grab_token);
extern int32_t wmwl_text_input_grab_active(const TextInputCoreState *core);
extern uint32_t wmwl_text_input_popup_role(uint32_t surface_present, uint32_t surface_role,
                                           uint32_t already_input_popup,
                                           uint32_t same_client);
extern uint64_t wmwl_text_input_popup_destroy_role(uint32_t role,
                                                   uint32_t input_popup_role);
extern uint64_t wmwl_text_input_popup_surface_gone_role(uint32_t role,
                                                        uint32_t input_popup_role,
                                                        uint32_t popup_referenced,
                                                        uint32_t xdg_popup_present);
extern uint32_t wmwl_text_input_popup_placement(
    uint32_t im_active, uint32_t active_ti_present, uint32_t ti_entered_present,
    uint32_t has_buffer, int32_t buffer_width, int32_t buffer_height, uint32_t has_rect,
    int32_t rect_x, int32_t rect_y, int32_t parent_origin_x, int32_t parent_origin_y,
    TextPopupPlacement *out);
extern uint32_t wmwl_text_input_popup_rect(uint32_t has_rect, int32_t x, int32_t y,
                                           int32_t width, int32_t height,
                                           TextPopupRect *out);

typedef struct TiRes {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_client *client;
    TextInputTiState st;
    char pending_surrounding[TI_TEXT_MAX];
    char surrounding[TI_TEXT_MAX];
} TiRes;

typedef struct ImRes {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_client *client;
    TextInputImState st;
    char commit_string[TI_TEXT_MAX];
    char preedit_text[TI_TEXT_MAX];
    struct wl_list popups;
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
    TextInputCoreState core;
} TextState;

static TextState g_text;
static TextInputImState g_dummy_im;
static TextInputTiState g_dummy_ti;
static const struct zwp_text_input_v3_interface text_input_impl;
static const struct zwp_input_method_v2_interface input_method_impl;
static const struct zwp_input_popup_surface_v2_interface popup_impl;
static const struct zwp_input_method_keyboard_grab_v2_interface grab_impl;

/* --- helpers -------------------------------------------------------------- */

static uint64_t ptr_token(const void *p) {
    return (uint64_t)(uintptr_t)p;
}

static TiRes *ti_from_token(uint64_t token) {
    return (TiRes *)(uintptr_t)token;
}

static ImRes *im_from_token(uint64_t token) {
    return (ImRes *)(uintptr_t)token;
}

static WmwlSurface *surface_from_token(uint64_t token) {
    return (WmwlSurface *)(uintptr_t)token;
}

static struct wl_resource *resource_from_token(uint64_t token) {
    return (struct wl_resource *)(uintptr_t)token;
}

static ImRes *primary_im_ptr(void) {
    return im_from_token(g_text.core.primary_im);
}

static void ti_clear_pending_text(TiRes *ti) {
    memset(ti->pending_surrounding, 0, sizeof ti->pending_surrounding);
}

static void ti_clear_latched_text(TiRes *ti) {
    memset(ti->surrounding, 0, sizeof ti->surrounding);
}

static void im_clear_pending_text(ImRes *im) {
    if (im == NULL) return;
    memset(im->commit_string, 0, sizeof im->commit_string);
    memset(im->preedit_text, 0, sizeof im->preedit_text);
}

static void popup_unlist(WmwlHost *h, WmwlSurface *s) {
    if (h == NULL || s == NULL) return;
    if (!wl_list_empty(&s->link_popup)) {
        wl_list_remove(&s->link_popup);
        wl_list_init(&s->link_popup);
        mark_dirty(h);
    }
}

static void popup_send_rect(TiPopup *p, TiRes *ti);
static void im_sync_popups(ImRes *im);
static void im_send_popup_rects(ImRes *im, TiRes *ti);

static void im_do_activate(ImRes *im) {
    if (im == NULL || im->resource == NULL || im->st.unavailable) return;
    zwp_input_method_v2_send_activate(im->resource);
}

static void im_do_state(ImRes *im, TiRes *ti) {
    if (im == NULL || im->resource == NULL || im->st.unavailable) return;
    if (ti == NULL) return;
    zwp_input_method_v2_send_surrounding_text(im->resource, ti->surrounding,
                                              ti->st.cursor, ti->st.anchor);
    zwp_input_method_v2_send_text_change_cause(im->resource, ti->st.cause);
    zwp_input_method_v2_send_content_type(im->resource, ti->st.hint, ti->st.purpose);
    zwp_input_method_v2_send_done(im->resource);
    im_sync_popups(im);
    im_send_popup_rects(im, ti);
}

static void im_do_deactivate(ImRes *im) {
    if (im == NULL || im->resource == NULL || im->st.unavailable) return;
    zwp_input_method_v2_send_deactivate(im->resource);
    zwp_input_method_v2_send_done(im->resource);
    im_sync_popups(im);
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
    int32_t im_active = (im != NULL && im->st.active != 0u) ? 1 : 0;
    uint64_t active_ti_token = (im != NULL) ? im->st.active_ti : 0ULL;
    TiRes *ti = (im_active != 0 && active_ti_token != 0ULL)
        ? ti_from_token(active_ti_token) : NULL;
    WmwlSurface *parent = (ti != NULL) ? surface_from_token(ti->st.entered) : NULL;
    int has_buffer = s->buffer != NULL;
    int32_t w = has_buffer ? surface_logical_w(s) : 0;
    int32_t ht = has_buffer ? surface_logical_h(s) : 0;
    int32_t parent_ox = 0;
    int32_t parent_oy = 0;
    int has_rect = (ti != NULL && ti->st.has_rect != 0u) ? 1 : 0;
    if (parent != NULL) {
        parent_ox = parent->sx - surface_geo_x(parent);
        parent_oy = parent->sy - surface_geo_y(parent);
    }
    TextPopupPlacement placement;
    placement.visible = 0u;
    placement.x = 0;
    placement.y = 0;
    uint32_t visible = wmwl_text_input_popup_placement(
        im_active != 0 ? 1u : 0u,
        active_ti_token != 0ULL ? 1u : 0u,
        parent != NULL ? 1u : 0u,
        has_buffer ? 1u : 0u, w, ht, has_rect ? 1u : 0u,
        has_rect ? ti->st.rx : 0, has_rect ? ti->st.ry : 0,
        parent_ox, parent_oy, &placement);
    if (visible == 0u) {
        popup_unlist(h, s);
        s->popup_parent = NULL;
        mark_dirty(h);
        return;
    }
    s->popup_parent = parent;
    s->sw = w;
    s->sh = ht;
    s->sx = placement.x;
    s->sy = placement.y;
    if (wl_list_empty(&s->link_popup)) wl_list_insert(h->popups.prev, &s->link_popup);
    mark_dirty(h);
}

static void im_sync_popups(ImRes *im) {
    if (im == NULL) return;
    TiPopup *p;
    wl_list_for_each(p, &im->popups, link) popup_sync_one(p);
}

static void popup_send_rect(TiPopup *p, TiRes *ti) {
    if (p == NULL || p->resource == NULL || ti == NULL) return;
    TextPopupRect rect;
    rect.valid = 0u;
    rect.x = 0; rect.y = 0; rect.w = 0; rect.h = 0;
    uint32_t valid = wmwl_text_input_popup_rect(
        ti->st.has_rect != 0u ? 1u : 0u,
        ti->st.rx, ti->st.ry, ti->st.rw, ti->st.rh, &rect);
    if (valid == 0u) return;
    zwp_input_popup_surface_v2_send_text_input_rectangle(
        p->resource, rect.x, rect.y, rect.w, rect.h);
    popup_sync_one(p);
}

static void im_send_popup_rects(ImRes *im, TiRes *ti) {
    if (im == NULL) return;
    TiPopup *p;
    wl_list_for_each(p, &im->popups, link) popup_send_rect(p, ti);
}

/* text-input enter/leave carry a wl_surface argument, and libwayland-server
 * poisons the whole client when an event references another client's object.
 * Only ever address a text input with a surface belonging to its own client. */
static void ti_send_leave(TiRes *ti, WmwlSurface *surface) {
    if (ti == NULL || ti->resource == NULL || surface == NULL || surface->resource == NULL) return;
    if (wl_resource_get_client(ti->resource) != wl_resource_get_client(surface->resource)) return;
    zwp_text_input_v3_send_leave(ti->resource, surface->resource);
}

/* --- text input requests ------------------------------------------------- */

static void ti_resource_destroy(struct wl_resource *res) {
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL) return;
    ImRes *primary = primary_im_ptr();
    uint32_t actions = wmwl_text_input_ti_destroy(
        &g_text.core, primary != NULL ? &primary->st : &g_dummy_im, ptr_token(ti));
    if ((actions & TEXT_INPUT_ACT_IM_CLEAR_PENDING_TEXT) != 0u) {
        im_clear_pending_text(primary);
    }
    if ((actions & TEXT_INPUT_ACT_IM_DEACTIVATE) != 0u) im_do_deactivate(primary);
    wl_list_remove(&ti->link);
    free(ti);
}

static void ti_enable_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL) return;
    uint32_t actions = wmwl_text_input_ti_enable(&ti->st);
    if ((actions & TEXT_INPUT_REQ_CLEAR_PENDING_TEXT) != 0u) ti_clear_pending_text(ti);
}

static void ti_disable_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL) return;
    uint32_t actions = wmwl_text_input_ti_disable(&ti->st);
    if ((actions & TEXT_INPUT_REQ_CLEAR_PENDING_TEXT) != 0u) ti_clear_pending_text(ti);
}

static void ti_set_surrounding_req(struct wl_client *client, struct wl_resource *res,
                                   const char *text, int32_t cursor, int32_t anchor) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL) return;
    uint32_t actions = wmwl_text_input_ti_set_surrounding(&ti->st, cursor, anchor);
    if ((actions & TEXT_INPUT_REQ_ACCEPT) == 0u) return;
    if (text != NULL) {
        size_t n = strlen(text);
        if (n >= sizeof ti->pending_surrounding) n = sizeof ti->pending_surrounding - 1u;
        memcpy(ti->pending_surrounding, text, n);
        ti->pending_surrounding[n] = 0;
    } else {
        ti->pending_surrounding[0] = 0;
    }
}

static void ti_set_change_cause_req(struct wl_client *client, struct wl_resource *res,
                                    uint32_t cause) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL) return;
    (void)wmwl_text_input_ti_set_cause(&ti->st, cause);
}

static void ti_set_content_type_req(struct wl_client *client, struct wl_resource *res,
                                    uint32_t hint, uint32_t purpose) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL) return;
    (void)wmwl_text_input_ti_set_content_type(&ti->st, hint, purpose);
}

static void ti_set_cursor_rectangle_req(struct wl_client *client, struct wl_resource *res,
                                        int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL) return;
    (void)wmwl_text_input_ti_set_rect(&ti->st, x, y, width, height);
}

static void ti_commit_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    TiRes *ti = wl_resource_get_user_data(res);
    if (ti == NULL) return;
    ImRes *primary = primary_im_ptr();
    uint32_t actions = wmwl_text_input_ti_commit(
        &g_text.core, &ti->st, primary != NULL ? &primary->st : &g_dummy_im,
        ptr_token(ti));
    if ((actions & TEXT_INPUT_ACT_IM_CLEAR_PENDING_TEXT) != 0u) {
        im_clear_pending_text(primary);
    }
    if ((actions & TEXT_INPUT_ACT_IM_DEACTIVATE) != 0u) im_do_deactivate(primary);
    if ((actions & TEXT_INPUT_ACT_CLEAR_PENDING_TEXT) != 0u) ti_clear_pending_text(ti);
    if ((actions & TEXT_INPUT_ACT_CLEAR_LATCHED_TEXT) != 0u) ti_clear_latched_text(ti);
    if ((actions & TEXT_INPUT_ACT_LATCH_SURROUNDING) != 0u) {
        memcpy(ti->surrounding, ti->pending_surrounding, sizeof ti->surrounding);
    }
    if ((actions & TEXT_INPUT_ACT_IM_ACTIVATE) != 0u) im_do_activate(primary);
    if ((actions & TEXT_INPUT_ACT_IM_STATE) != 0u) im_do_state(primary, ti);
    if ((actions & TEXT_INPUT_ACT_SEND_DONE) != 0u && ti->resource != NULL) {
        zwp_text_input_v3_send_done(ti->resource, ti->st.commit_count);
    }
}

static const struct zwp_text_input_v3_interface text_input_impl = {
    .destroy = wmwl_resource_release,
    .enable = ti_enable_req,
    .disable = ti_disable_req,
    .set_surrounding_text = ti_set_surrounding_req,
    .set_text_change_cause = ti_set_change_cause_req,
    .set_content_type = ti_set_content_type_req,
    .set_cursor_rectangle = ti_set_cursor_rectangle_req,
    .commit = ti_commit_req,
};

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
    .destroy = wmwl_resource_release,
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

static void popup_resource_destroy(struct wl_resource *res) {
    TiPopup *p = wl_resource_get_user_data(res);
    if (p == NULL) return;
    WmwlHost *h = g_text.host != NULL ? g_text.host : &g_host;
    WmwlSurface *s = p->surface;
    if (s != NULL && s->input_popup_role) {
        popup_unlist(h, s);
        uint64_t packed = wmwl_text_input_popup_destroy_role(
            (uint32_t)s->role, (uint32_t)s->input_popup_role);
        s->role = (int)(packed & 0xffffffffu);
        s->input_popup_role = (int)(packed >> 32u);
        s->popup_parent = NULL;
        mark_dirty(h);
    }
    wl_list_remove(&p->link);
    free(p);
}

static const struct zwp_input_popup_surface_v2_interface popup_impl = {
    .destroy = wmwl_resource_release,
};

static void grab_resource_destroy(struct wl_resource *res) {
    ImRes *im = wl_resource_get_user_data(res);
    uint64_t token = ptr_token(res);
    if (im != NULL) {
        wmwl_text_input_grab_destroy(&g_text.core, &im->st, token);
    } else {
        TextInputImState zero;
        memset(&zero, 0, sizeof zero);
        wmwl_text_input_grab_destroy(&g_text.core, &zero, token);
    }
}

static const struct zwp_input_method_keyboard_grab_v2_interface grab_impl = {
    .release = wmwl_resource_release,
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
    uint32_t same_client = (s != NULL && surface_client(s) == client) ? 1u : 0u;
    uint32_t role_decision = wmwl_text_input_popup_role(
        s != NULL ? 1u : 0u, s != NULL ? (uint32_t)s->role : 0u,
        (s != NULL && s->input_popup_role) ? 1u : 0u, same_client);
    if (role_decision == TEXT_POPUP_ROLE_ERROR) {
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
    TiRes *active = ti_from_token(g_text.core.active_ti);
    if (im->st.active && active != NULL && active->st.has_rect) {
        popup_send_rect(p, active);
    }
}

static void im_grab_keyboard(ImRes *im, uint32_t id) {
    struct wl_client *client = im->client;
    struct wl_resource *old = resource_from_token(im->st.keyboard_grab);
    struct wl_resource *r = wl_resource_create(client, &zwp_input_method_keyboard_grab_v2_interface,
                                              1, id);
    uint64_t new_token = r != NULL ? ptr_token(r) : 0ULL;
    if (r != NULL) wl_resource_set_implementation(r, &grab_impl, im, grab_resource_destroy);
    uint32_t actions = wmwl_text_input_im_grab(
        &g_text.core, &im->st, ptr_token(im), new_token);
    if ((actions & TEXT_INPUT_ACT_DESTROY_OLD_GRAB) != 0u && old != NULL) {
        wl_resource_destroy(old);
    }
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlHost *h = g_text.host != NULL ? g_text.host : &g_host;
    if ((actions & TEXT_INPUT_ACT_SEND_KEYMAP) != 0u) grab_send_keymap(h, r);
    if ((actions & TEXT_INPUT_ACT_SEND_MODIFIERS) != 0u) grab_send_modifiers(h, r);
    if ((actions & TEXT_INPUT_ACT_SEND_REPEAT) != 0u) {
        zwp_input_method_keyboard_grab_v2_send_repeat_info(r, h->repeat_rate, h->repeat_delay);
    }
}

int im_keyboard_grab_active(WmwlHost *h) {
    (void)h;
    return wmwl_text_input_grab_active(&g_text.core) != 0 ? 1 : 0;
}

void im_keyboard_grab_key(WmwlHost *h, uint32_t evdev, int pressed, uint32_t time) {
    if (h == NULL || g_text.core.grab_res == 0ULL) return;
    struct wl_resource *grab = resource_from_token(g_text.core.grab_res);
    if (grab == NULL) return;
    uint32_t serial = wl_display_next_serial(h->display);
    zwp_input_method_keyboard_grab_v2_send_key(grab, serial, time, evdev,
        pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
}

void im_keyboard_grab_modifiers(WmwlHost *h) {
    if (h == NULL || g_text.core.grab_res == 0ULL) return;
    struct wl_resource *grab = resource_from_token(g_text.core.grab_res);
    if (grab == NULL) return;
    grab_send_modifiers(h, grab);
}

void im_keyboard_grab_keymap(WmwlHost *h) {
    if (h == NULL || g_text.core.grab_res == 0ULL) return;
    struct wl_resource *grab = resource_from_token(g_text.core.grab_res);
    if (grab == NULL) return;
    grab_send_keymap(h, grab);
}

/* --- input method requests/state ---------------------------------------- */

static void im_resource_destroy(struct wl_resource *res) {
    ImRes *im = wl_resource_get_user_data(res);
    if (im == NULL) return;
    struct wl_resource *saved_grab = resource_from_token(im->st.keyboard_grab);
    (void)wmwl_text_input_im_destroy(&g_text.core, &im->st, ptr_token(im));
    TiPopup *p, *tmp;
    wl_list_for_each_safe(p, tmp, &im->popups, link) {
        struct wl_resource *pr = p->resource;
        p->resource = NULL;
        p->im = NULL;
        if (pr != NULL) wl_resource_destroy(pr);
    }
    if (saved_grab != NULL) {
        wl_resource_destroy(saved_grab);
    }
    wl_list_remove(&im->link);
    free(im);
}

static void im_commit_string_req(struct wl_client *client, struct wl_resource *res,
                                 const char *text) {
    (void)client;
    ImRes *im = wl_resource_get_user_data(res);
    if (im == NULL) return;
    size_t n = 0;
    if (text != NULL) {
        n = strlen(text);
        if (n >= sizeof im->commit_string) n = sizeof im->commit_string - 1u;
        memcpy(im->commit_string, text, n);
        im->commit_string[n] = 0;
    } else {
        im->commit_string[0] = 0;
    }
    (void)wmwl_text_input_im_commit_string(&im->st, (uint32_t)n);
}

static void im_preedit_req(struct wl_client *client, struct wl_resource *res,
                           const char *text, int32_t cursor_begin, int32_t cursor_end) {
    (void)client;
    ImRes *im = wl_resource_get_user_data(res);
    if (im == NULL) return;
    size_t n = 0;
    if (text != NULL) {
        n = strlen(text);
        if (n >= sizeof im->preedit_text) n = sizeof im->preedit_text - 1u;
        memcpy(im->preedit_text, text, n);
        im->preedit_text[n] = 0;
    } else {
        im->preedit_text[0] = 0;
    }
    (void)wmwl_text_input_im_set_preedit(&im->st, (uint32_t)n, cursor_begin, cursor_end);
}

static void im_delete_req(struct wl_client *client, struct wl_resource *res,
                          uint32_t before_length, uint32_t after_length) {
    (void)client;
    ImRes *im = wl_resource_get_user_data(res);
    if (im == NULL) return;
    (void)wmwl_text_input_im_delete(&im->st, before_length, after_length);
}

static void im_commit_req(struct wl_client *client, struct wl_resource *res, uint32_t serial) {
    (void)client;
    ImRes *im = wl_resource_get_user_data(res);
    if (im == NULL) return;
    TextInputImState before = im->st;
    TiRes *ti = ti_from_token(g_text.core.active_ti);
    uint32_t actions = wmwl_text_input_im_commit(
        &g_text.core, &im->st, ti != NULL ? &ti->st : &g_dummy_ti,
        g_text.core.active_ti, serial);
    if ((actions & TEXT_INPUT_ACT_SEND_PREEDIT) != 0u && ti != NULL
        && ti->resource != NULL) {
        zwp_text_input_v3_send_preedit_string(ti->resource, im->preedit_text,
                                              before.preedit_begin, before.preedit_end);
    } else if ((actions & TEXT_INPUT_ACT_SEND_PREEDIT_CLEAR) != 0u && ti != NULL
               && ti->resource != NULL) {
        zwp_text_input_v3_send_preedit_string(ti->resource, "", 0, 0);
    }
    if ((actions & TEXT_INPUT_ACT_SEND_COMMIT) != 0u && ti != NULL
        && ti->resource != NULL) {
        zwp_text_input_v3_send_commit_string(ti->resource, im->commit_string);
    }
    if ((actions & TEXT_INPUT_ACT_SEND_DELETE) != 0u && ti != NULL
        && ti->resource != NULL) {
        zwp_text_input_v3_send_delete_surrounding_text(ti->resource, before.del_before,
                                                       before.del_after);
    }
    if ((actions & TEXT_INPUT_ACT_SEND_DONE) != 0u && ti != NULL
        && ti->resource != NULL) {
        zwp_text_input_v3_send_done(ti->resource, ti->st.commit_count);
    }
    if ((actions & TEXT_INPUT_ACT_IM_CLEAR_PENDING_TEXT) != 0u) {
        im_clear_pending_text(im);
    }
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
    .destroy = wmwl_resource_release,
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
    TiRes *active = ti_from_token(g_text.core.active_ti);
    uint32_t actions = wmwl_text_input_im_acquire(
        &g_text.core, &im->st, ptr_token(im), g_text.core.active_ti,
        (active != NULL && active->st.enabled != 0u) ? 1u : 0u);
    if ((actions & TEXT_INPUT_ACT_IM_UNAVAILABLE) != 0u) {
        zwp_input_method_v2_send_unavailable(r);
        return;
    }
    if ((actions & TEXT_INPUT_ACT_IM_CLEAR_PENDING_TEXT) != 0u) im_clear_pending_text(im);
    if ((actions & TEXT_INPUT_ACT_IM_ACTIVATE) != 0u) im_do_activate(im);
    if ((actions & TEXT_INPUT_ACT_IM_STATE) != 0u) im_do_state(im, active);
}

static const struct zwp_input_method_manager_v2_interface input_method_manager_impl = {
    .get_input_method = input_method_manager_get,
    .destroy = wmwl_resource_release,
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
        uint64_t want = 0ULL;
        if (target != NULL && target->resource != NULL
            && surface_client(target) == ti->client)
            want = ptr_token(target);
        uint64_t old_entered = ti->st.entered;
        ImRes *primary = primary_im_ptr();
        uint32_t actions = wmwl_text_input_ti_focus(
            &g_text.core, &ti->st, primary != NULL ? &primary->st : &g_dummy_im,
            ptr_token(ti), want);
        if ((actions & TEXT_INPUT_ACT_SEND_LEAVE) != 0u) {
            ti_send_leave(ti, surface_from_token(old_entered));
        }
        if ((actions & TEXT_INPUT_ACT_IM_CLEAR_PENDING_TEXT) != 0u) {
            im_clear_pending_text(primary);
        }
        if ((actions & TEXT_INPUT_ACT_IM_DEACTIVATE) != 0u) im_do_deactivate(primary);
        if ((actions & TEXT_INPUT_ACT_CLEAR_PENDING_TEXT) != 0u) ti_clear_pending_text(ti);
        if ((actions & TEXT_INPUT_ACT_CLEAR_LATCHED_TEXT) != 0u) ti_clear_latched_text(ti);
        if ((actions & TEXT_INPUT_ACT_SEND_ENTER) != 0u && ti->resource != NULL) {
            WmwlSurface *want_surface = surface_from_token(want);
            if (want_surface != NULL && want_surface->resource != NULL) {
                zwp_text_input_v3_send_enter(ti->resource, want_surface->resource);
            }
        }
    }
}

void text_input_surface_gone(WmwlHost *h, WmwlSurface *s) {
    (void)h;
    if (!g_text.ready || s == NULL) return;
    uint64_t surface_token = ptr_token(s);
    TiRes *ti;
    wl_list_for_each(ti, &g_text.inputs, link) {
        ImRes *primary = primary_im_ptr();
        uint32_t actions = wmwl_text_input_ti_surface_gone(
            &g_text.core, &ti->st, primary != NULL ? &primary->st : &g_dummy_im,
            ptr_token(ti), surface_token);
        if ((actions & TEXT_INPUT_ACT_IM_CLEAR_PENDING_TEXT) != 0u) {
            im_clear_pending_text(primary);
        }
        if ((actions & TEXT_INPUT_ACT_IM_DEACTIVATE) != 0u) im_do_deactivate(primary);
        if ((actions & TEXT_INPUT_ACT_SEND_LEAVE) != 0u) ti_send_leave(ti, s);
        if ((actions & TEXT_INPUT_ACT_CLEAR_PENDING_TEXT) != 0u) ti_clear_pending_text(ti);
        if ((actions & TEXT_INPUT_ACT_CLEAR_LATCHED_TEXT) != 0u) ti_clear_latched_text(ti);
    }
    int popup_referenced = 0;
    ImRes *im;
    wl_list_for_each(im, &g_text.ims, link) {
        TiPopup *p;
        wl_list_for_each(p, &im->popups, link) {
            if (p->surface == s) {
                p->surface = NULL;
                popup_referenced = 1;
            }
        }
    }
    uint64_t packed = wmwl_text_input_popup_surface_gone_role(
        (uint32_t)s->role, (uint32_t)s->input_popup_role,
        popup_referenced ? 1u : 0u, s->xdg_popup != NULL ? 1u : 0u);
    s->role = (int)(packed & 0xffffffffu);
    s->input_popup_role = (int)(packed >> 32u);
    if (popup_referenced) s->popup_parent = NULL;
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
    memset(&g_text.core, 0, sizeof g_text.core);
    g_text.ready = 0;
    g_text.host = NULL;
}
