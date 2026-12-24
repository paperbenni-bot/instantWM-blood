# Wayland protocol coverage

Target: everything Hyprland exposes (minus Hyprland-proprietary interfaces
that make no sense for instantWM), implemented in the nested host and
advertised only when functional. Verify each against the Hyprland source
(`src/protocols/`) and the wayland-protocols / wlroots XMLs.

Status: [x] implemented, [~] partial/stub, [ ] missing.

## Core / shell
- [x] wl_compositor, wl_subcompositor, wl_shm, wl_seat, wl_output
- [x] xdg-shell (xdg_wm_base)
- [x] zwlr_layer_shell_v1
- [x] ext_session_lock_v1
- [x] xwayland-shell-v1 (XWayland agent)

## Desktop integration
- [x] xdg-decoration-unstable-v1 (client-side reply)
- [x] xdg-activation-v1
- [x] cursor-shape-v1
- [x] wp-fractional-scale-v1
- [~] text-input-v3 + input-method-v2 (stub only)
- [x] xdg-foreign (v1/v2)
- [x] xdg-dialog-v1
- [x] xdg-toplevel-icon-v1 (manager/icon objects, name + shm buffers, double-buffered on commit; stored for the WM via `WlHost.toplevel_icon_*`; bar rendering not wired yet)
- [~] xdg-toplevel-drag-v1
- [x] xdg-output-unstable-v1

## Input
- [x] wl_seat pointer/keyboard/touch (via parent seat)
- [x] zwp_pointer_constraints_v1
- [x] zwp_relative_pointer_v1
- [x] zwp_pointer_warp_v1
- [x] zwp_keyboard_shortcuts_inhibit_v1
- [x] zwp_virtual_keyboard_v1
- [x] zwlr_virtual_pointer_v1
- [ ] zwp_tablet_v2 + tablet pad
- [~] wp_cursor_shape (done), wp_pointer_gestures_v1
- [ ] zwp_input_method_v2 full flow
- [x] ext_transient_seat_v1 (empty-capability wl_seat per created seat, ready with global name, global removed on destroy)
- [ ] touchpad hints (wl_touchpad_hints)

## Data / clipboard
- [x] wl_data_device_manager (clipboard, primary, DnD basics)
- [x] wp_primary_selection
- [x] ext_data_control_v1
- [x] zwlr_data_control_v1
- [~] wl_drm / linux-dmabuf feedback v4

## Session / idle / power
- [x] ext_idle_notifier_v1, zwp_idle_inhibit_manager_v1
- [x] ext_session_lock (done), zwp_output_power_management
- [ ] wlr-gamma-control-unstable-v1
- [ ] wp_drm_lease_device_v1
- [x] tearing-control-v1

## Output / presentation
- [x] wp_presentation_time
- [x] zwlr_screencopy_manager_v1
- [ ] ext_image_copy_capture_v1 + ext_output_image_capture_source
- [x] zwlr_output_management_unstable_v1
- [x] zxdg_output_manager_v1
- [x] wp_viewporter
- [x] wp_single_pixel_buffer_v1
- [x] wp_alpha_modifier_v1
- [x] wp_fifo_v1, wp_commit_timing_v1
- [x] wp_content_type_v1
- [x] xdg_toplevel_icon (see xdg-toplevel-icon-v1 above)

## WM-facing / workspace
- [x] ext_foreign_toplevel_list_v1
- [x] zwlr_foreign_toplevel_management_v1
- [~] ext_workspace_v1 (one group per output, workspaces = instantWM tags 1..20; commit/stop/create/activate/remove; activate switches the WM tag via NetCurrentDesktop; state/name sync hooks `WlHost.workspaces_sync`/`workspace_set_name` + policy exist, runtime call sites pending)
- [ ] hyprland-style global shortcuts (use the freedesktop portal instead)
- [ ] ext_focus_object / focus grab (if standardised)
- [ ] security-context-v1 (for sandboxes)

## Rendering
- [x] EGL/GLES2 composition, shm buffers
- [x] dmabuf import (linux-dmabuf) + explicit sync (linux-drm-syncobj)

Note: DRM/KMS hardware paths remain TODO(hw) until tested on a machine with a GPU.

## Extra protocol notes

- `ext_workspace_manager_v1` maps the nested host's single output to one
  workspace group. Workspaces are instantWM tags: default 20 workspaces named
  `"1".."20"` with ids `"tag-1".."tag-20"`, 1-D coordinates 0..n-1, and
  active/urgent state from the same bitmask layout as `TagMask`.
  `activate` commits a single active tag and pushes
  `WM_CLIENT_MSG_WORKSPACE_ACTIVATE`, which the backend translates to
  `ClientMsgKind.NetCurrentDesktop`. `deactivate` clears the active bit only
  while another workspace remains active (the WM always views a tag).
  `create_workspace` appends a dynamic workspace (removable with `remove`);
  removing the active workspace activates the first remaining one.
- `xdg_toplevel_icon_v1` copies square wl_shm icon buffers to RGBA when
  `set_icon` is requested, applies them on the next `wl_surface.commit`, keeps
  the icon after the icon object is destroyed, resets on null/empty icons,
  and posts `immutable`/`no_buffer`/`invalid_buffer` protocol errors. Applied
  icons queue a property notify with `WM_PROP_ID_ICON` and are queried with
  `WlHost.toplevel_icon_name/size/pixels`.
- `ext_transient_seat_v1` creates a new wl_seat global per transient seat
  object with no capabilities; requests for pointer/keyboard/touch raise
  `missing_capability`. Destroying the transient seat destroys bound seat
  resources and removes the global; destroying the manager leaves seats alive.
