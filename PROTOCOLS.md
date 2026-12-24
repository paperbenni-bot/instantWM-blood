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
- [x] text-input-v3 (enter/leave focus, enable/disable, double-buffered surrounding/content/cause/rect state, commit done serial, IME preedit/commit/delete delivery)
- [x] input-method-v2 (activate/deactivate + state events, preedit/commit/delete applied on commit(serial), unavailable, popup object/text_input_rectangle, keyboard grab; input-method popup surfaces get the input_popup role, are sized from their buffer, mapped only while the input method is active, and composited in the popup layer at the focused text input surface origin + reported text_input_rectangle; deactivation/text-input focus loss hides them and WM reconfiguration repositions them)
- [x] xdg-foreign (v1/v2)
- [x] xdg-dialog-v1
- [~] xdg-toplevel-icon-v1 (manager/icon objects, name + shm buffers, double-buffered on commit; stored for the WM via `WlHost.toplevel_icon_*`; bar/compositor display still not wired)
- [~] xdg-toplevel-drag-v1
- [x] xdg-output-unstable-v1

## Input
- [x] wl_seat pointer/keyboard (via parent seat)
- [~] wl_seat touch (parent capability forwarded, wl_touch down/up/motion/frame/cancel + shape/orientation v6+, per-contact surface focus, pointer-button emulation for clients without wl_touch, WM TouchBegin focus; touch drag/WM touch gesture capture pending)
- [x] zwp_pointer_constraints_v1
- [x] zwp_relative_pointer_v1
- [x] zwp_pointer_warp_v1
- [x] zwp_keyboard_shortcuts_inhibit_v1
- [x] zwp_virtual_keyboard_v1
- [x] zwlr_virtual_pointer_v1
- [~] zwp_tablet_v2 + tablet pad (manager/seat/tablet/tool/pad/group/ring/strip/dial objects, descriptors, tool axes/tip/buttons/frame, pad button/ring/strip/dial/mode events; parent manager binding + forwarding and host-injected path; DRM/libinput tablet devices still use pointer fallback)
- [x] wp_cursor_shape, wp_pointer_gestures_v1 (swipe/pinch/hold objects on wl_pointer, v1-v3 gating, focused-pointer routing, parent manager binding + forwarding, host-injected path)
- [x] ext_transient_seat_v1 (empty-capability wl_seat per created seat, ready with global name, global removed on destroy)
- [ ] touchpad hints (wl_touchpad_hints) — no `wl_touchpad_hints` XML/spec exists in installed wayland-protocols 1.45, upstream wlr-protocols or Hyprland protocols (touchpad gestures are covered by `zwp_pointer_gestures_v1`); not advertised

## Data / clipboard
- [x] wl_data_device_manager (clipboard, primary, DnD basics)
- [x] wp_primary_selection
- [x] ext_data_control_v1
- [x] zwlr_data_control_v1
- [~] wl_drm / linux-dmabuf feedback v4

## Session / idle / power
- [x] ext_idle_notifier_v1, zwp_idle_inhibit_manager_v1
- [x] ext_session_lock (done), zwp_output_power_management
- [x] wlr-gamma-control-unstable-v1 (manager + per-output exclusive control, gamma_size 256, 3x256 uint16 table validation with invalid_gamma, cached table, GLES2 shader gamma LUT applied by the nested/headless scene renderer and restored on control destroy; hardware KMS gamma TODO(hw))
- [~] wp_drm_lease_device_v1 (device global with drm_fd handshake + empty connector list in nested; real connector offers from DRM backend where present; lease request validation empty/duplicate/wrong-device, submit denial via finished, release/destroy paths; DRM lease fd creation/revocation bridge in wayland_drm.c and output handover are TODO(hw) untested)
- [x] tearing-control-v1

## Output / presentation
- [x] wp_presentation_time
- [x] zwlr_screencopy_manager_v1
- [~] ext_image_copy_capture_v1 + ext_image_capture_source_v1 (managers + output and foreign-toplevel capture sources, sessions with buffer_size/XRGB8888 shm_format/done + stopped, frames with attach/damage validation, buffer-constraint failure, transform/damage/presentation_time/ready, real scene/toplevel pixel readback and 1-frame-constrained sessions; pointer-cursor session handshake + 16x16 ARGB fallback-cursor frames; dmabuf constraints not advertised, paint_cursors option accepted but cursor not composited, cursor position/hotspot events emitted at session creation only)
- [x] zwlr_output_management_unstable_v1
- [x] zxdg_output_manager_v1
- [x] wp_viewporter
- [x] wp_single_pixel_buffer_v1
- [x] wp_alpha_modifier_v1
- [x] wp_fifo_v1, wp_commit_timing_v1
- [x] wp_content_type_v1
- [~] xdg_toplevel_icon (see xdg-toplevel-icon-v1 above; display not wired)

## WM-facing / workspace
- [x] ext_foreign_toplevel_list_v1
- [x] zwlr_foreign_toplevel_management_v1
- [~] ext_workspace_v1 (one group per output, workspaces = instantWM tags 1..20; commit/stop/create/activate/remove; activate switches the WM tag via NetCurrentDesktop; state/name sync hooks `WlHost.workspaces_sync`/`workspace_set_name` + policy exist, runtime call sites pending)
- [ ] hyprland-style global shortcuts (use the freedesktop portal instead)
- [ ] ext_focus_object / focus grab (if standardised)
- [x] security-context-v1 (manager, create_listener validation + metadata single-shot/set/commit errors, listener event source accepts connections directly into the host wl_display and keeps listening after creator disconnect until close_fd hangs up; accepted clients recorded host-side and filtered from the security-context manager plus privileged/control globals; metadata is not yet forwarded to WM rules/policy)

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
- `wl_touch` capability is pushed to bound wl_seat objects when the parent
  seat advertises touch, when a DRM/libinput touch device appears, or through
  the native test hook. `wayland_touch.c` owns contact state: down targets the
  surface under the point (creating a per-contact focus), motion/up/frame/
  cancel and v6 shape/orientation forward to that client's wl_touch objects,
  and clients without any wl_touch object get wl_pointer enter/motion/left
  button emulation. Touch-down queues `WM_EVENT_TOUCH_BEGIN` so the runtime
  focuses the touched window; DRM libinput touch feeds the same entry points
  (so down/motion/up/cancel/frame all reach clients). Session lock still only
  cancels sequences, and compositor-owned touch drag/gesture capture is not
  ported yet.
- `wp_pointer_gestures_v1` serves swipe/pinch (v1/v2) and hold (v3) gesture
  objects created on a wl_pointer; events are only delivered while that
  pointer has a focused surface. The parent compositor's gesture manager, if
  present, is bound and its gesture objects forward into the same path.
- `zwp_tablet_v2` advertises version 2 and keeps a host-side model of
  tablets, tools and pads. Existing devices are announced to newly bound
  tablet seats; tool events target the client whose surface is under the tool
  (proximity in/out, motion, pressure/distance/tilt/rotation/slider/wheel,
  buttons, tip down/up, frame, descriptor bursts), and a tip-down focuses the
  hovered window via NetActiveWindow. Pad groups announce buttons, ring,
  strip and dial, and forward button/ring/strip/dial/mode/enter/leave events.
  Parent tablet devices are bound and described lazily on their done event;
  host-injected devices/events are covered by the native roundtrip test.
- `wlr_gamma_control_manager_v1`/`wlr_gamma_control_v1` live in
  `wayland_gamma.c`. A control receives `gamma_size` (256), validates the fd
  as exactly `3 * 256` little-endian `uint16_t` entries (protocol error
  `invalid_gamma` otherwise), caches the table and applies it through a GLES2
  LUT in the shared scene shader; a second control on the same output gets
  `failed`; destroying the control restores identity. Queries:
  `WlHost.gamma_active/gamma_table`.
- `wp_drm_lease_device_v1` lives in `wayland_drm_lease.c` with hardware
  helpers in `wayland_drm.c`. Nested hosts advertise the device with no
  connectors (the handshake still sends a DRM node fd when one is open);
  DRM connectors are offered where the DRM backend has them. Requests reject
  empty/duplicate/wrong-device requests with protocol errors and receive
  `finished` when no lease can be granted; device release sends `released`.
  Real `drmModeCreateLease` object-set creation/revocation is compiled but
  TODO(hw) / unverified and active-output handover is not implemented.
- `ext_image_copy_capture_manager_v1` plus output and foreign-toplevel source
  managers live in `wayland_image_capture.c`. Sessions advertise
  `buffer_size`, `shm_format(XRGB8888)` and `done` (no dmabuf constraints);
  output frames copy the composited scene readback, foreign-toplevel frames
  render only that surface tree, and both validate the attached shm buffer
  (wrong size/format -> `failed(buffer_constraints)`). Frames send
  `transform(normal)`, full-buffer `damage`, `presentation_time` then
  `ready`; destroying a captured toplevel stops its sessions. Pointer-cursor
  sessions implement the handshake and `get_capture_session`, emitting
  enter/position/hotspot once and 16x16 ARGB frames from the built-in cursor
  bitmap; theme cursor pixels, per-motion cursor events and dmabuf output
  remain partial.
- `wp_security_context_manager_v1` lives in `wayland_security_context.c`.
  `create_listener` validates a listening socket + valid close_fd and owns
  them; metadata setters are single-shot; `commit` starts an event-loop
  source accepting connections with `wl_client_create` on the host display.
  Accepted clients are tagged with the committed metadata (host-side query:
  `WlHost.security_context_accepted/security_context_clients`) and the
  display global filter hides the security-context manager, data-control,
  screenshot/image-capture, session-lock, output-management, input-method,
  virtual-input, gamma, DRM-lease, workspace and foreign-toplevel control
  globals. The listener survives creator disconnect and stops when close_fd
  hangs up. Sandbox metadata is not yet exposed to WM rules or exported to
  clients.
- Touchpad hints (`wl_touchpad_hints` or similar) were investigated and are
  absent from the installed wayland-protocols 1.45 and upstream
  wlr-protocols/Hyprland protocol sets; no global is invented. Use
  `zwp_pointer_gestures_v1` for touchpad gestures and `libinput`
  configuration for hardware hints.

- `zwp_text_input_manager_v3` and `zwp_input_method_manager_v2` share one
  state machine in `wayland_text_input.c`. Text-input focus follows the seat
  keyboard focus; committed enable/disable and state updates drive the single
  input method per seat (activate/deactivate, surrounding_text,
  text_change_cause, content_type, done). Input-method commits apply
  preedit/commit/delete onto the enabled text input only when the serial
  matches the number of done events issued, then send the text-input done
  serial. Keyboard grabs get keymap/modifiers/repeat/key events and divert
  seat keys while active. Input popup surfaces receive the input_popup role
  (role conflicts post `role`) and text_input_rectangle; while the input
  method is active, committed popup buffers are mapped in the popup layer at
  the focused text input surface origin plus the reported rectangle (buffer
  size / scale), hidden on deactivate or focus loss, repositioned when the
  parent is reconfigured, and removed with their input method or surface.
