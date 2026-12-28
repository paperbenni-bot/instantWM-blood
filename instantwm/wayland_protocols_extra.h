/*
 * wayland_protocols_extra.h - private interface for the extra Wayland
 * protocols implemented outside the original host split:
 *   ext-workspace-v1        (backend/wayland/desktop/workspace_host.blood)
 *   xdg-toplevel-icon-v1    (backend/wayland/desktop/toplevel_icon_host.blood)
 *   ext-transient-seat-v1   (backend/wayland/protocol/transient_seat.blood)
 *
 * The host struct is intentionally left untouched: each module keeps its
 * own side state keyed from the single process-global host handle.
 */

#ifndef INSTANTWM_WAYLAND_PROTOCOLS_EXTRA_H
#define INSTANTWM_WAYLAND_PROTOCOLS_EXTRA_H

#include "wayland_host.h"

/* Extra property-notification id (WM_EVENT_PROPERTY_NOTIFY.mode): the
 * toplevel icon changed; callers can fetch it with the query hooks below. */
#define WM_PROP_ID_ICON 5

/* Client-message sub-kind pushed when an ext-workspace client activates a
 * workspace. data[1] is the zero-based desktop index (monitor 0); the Blood
 * policy in backend/wayland/core/wayland.blood maps it to ClientMsgKind.NetCurrentDesktop. */
#define WM_CLIENT_MSG_WORKSPACE_ACTIVATE 4

/* Default workspace count: matches instantWM's default tag count. */
#define WM_WORKSPACES_DEFAULT 20u

/* --- ext-workspace-v1 (Blood host) --- */
void workspace_register(WmwlHost *h, struct wl_display *display);
void workspace_teardown(WmwlHost *h);
void workspace_output_bound(WmwlHost *h, struct wl_client *client,
                            struct wl_resource *output_res);
uint32_t wmwl_workspaces_count(uint64_t handle);
uint32_t wmwl_workspaces_state(uint64_t handle);
int32_t wmwl_workspaces_sync(uint64_t handle, uint32_t count,
                             uint32_t active_mask, uint32_t urgent_mask);
int32_t wmwl_workspace_set_name(uint64_t handle, uint32_t index,
                                const uint8_t *name, size_t name_len);
int32_t wmwl_test_workspace_state_bits(uint32_t active_mask,
                                       uint32_t urgent_mask, uint32_t index);

/* --- xdg-toplevel-icon-v1 --- */
void toplevel_icon_register(WmwlHost *h);
void toplevel_icon_teardown(WmwlHost *h);
void toplevel_icon_sync(WmwlHost *h);
int32_t wmwl_toplevel_icon_name(uint64_t handle, uint32_t win,
                                uint8_t *out, size_t cap);
int32_t wmwl_toplevel_icon_size(uint64_t handle, uint32_t win,
                                int32_t *out, size_t out_len);
int32_t wmwl_toplevel_icon_pixels(uint64_t handle, uint32_t win,
                                  uint8_t *out, size_t out_len);
int32_t wmwl_test_icon_is_empty(int32_t has_name, uint32_t buffer_count);

/* --- ext-transient-seat-v1 --- */
void wmwl_transient_seat_register(struct wl_display *display);

/* Tear down module side state after the display and clients are gone. */
void protocols_extra_teardown(WmwlHost *h);

/* --- native test hooks (wayland_protocol_tests.c) --- */
int32_t wmwl_test_protocol_globals(uint64_t handle);
int32_t wmwl_test_workspace(uint64_t handle);
int32_t wmwl_test_toplevel_icon(uint64_t handle);
int32_t wmwl_test_transient_seat(uint64_t handle);

#endif /* INSTANTWM_WAYLAND_PROTOCOLS_EXTRA_H */
