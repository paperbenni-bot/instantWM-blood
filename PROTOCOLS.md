# Wayland protocol coverage

Target: everything Hyprland exposes (minus Hyprland-proprietary interfaces
that make no sense for instantWM), implemented in the nested host and
advertised only when functional. Verify each against the Hyprland source
(`src/protocols/`) and the wayland-protocols / wlroots XMLs.

Status: [x] implemented, [~] partial/stub, [ ] missing.

## Core / shell
- [x] wl_compositor, wl_subcompositor, wl_shm, wl_seat, wl_output
- [x] wl_subcompositor + wl_subsurface (synchronized/desynchronized commit caching with recursive sync rule and parent-gated application, immediate desync/`set_desync` release, double-buffered child add/position/stacking with `place_above`/`place_below` against parent or siblings including children below the parent, destroy/unmap/parent-destroy cleanup, recursive subsurface input hit testing with parent-relative coordinates and per-surface input regions while preserving layer/popup/lock priority; pointer/touch native delivery uses hit-surface-local coordinates and unique subsurface ids; residual: WM touch-capture mode auto-delivers subsurface-of-toplevel targets instead of offering WM gesture claim, viewport/fifo staging is accumulated per sync commit, invalid place references ignored for adversarial compatibility)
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
- [x] xdg-toplevel-icon-v1 (manager/icon objects, name + shm buffers, double-buffered on commit; stored for the WM via `WlHost.toplevel_icon_*` plus `WM_PROP_ID_ICON` notify; `WaylandBackend.read_props` carries the icon into `WindowProps`/`Client`, `wm` bar title cell paints it scaled to bar height before the title text, scales/resamples through `PaintList.Blit` on both X11 and Wayland backends, and falls back to title text when absent/invalid or cleared)
- [x] xdg-toplevel-drag-v1 with managed floating and tiled drag handoff, cancellation, drop and source loss. Separate xdg-shell move and resize requests validate seat, serial ownership and resize edges.
- [x] xdg-output-unstable-v1

## Input
- [x] live `[input.*]` apply: nested Wayland updates parent pointer scroll factor (`wmwl_set_scroll_factor`), DRM reapplies tap/natural-scroll/accel/pointer-accel/left-handed to connected libinput devices (`wmwl_drm_input_devices`/`wmwl_drm_input_config`), X11 stays config-only like Rust; DRM hardware verification TODO(hw)
- [x] wl_seat pointer/keyboard (via parent seat)
- [x] wl_pointer.set_cursor client cursor surfaces (latest enter serial + focus-gated update, `WM_ROLE_CURSOR` with `wl_pointer.error.role` on conflicting roles, null surface hide, hotspot clamping `[0,w-1]/[0,h-1]`, ARGB/XRGB shm + solid + importable dmabuf buffers, buffer_scale/buffer_transform/viewporter source/destination, commit-timing via committed-buffer selection, `wl_surface.attach` x/y and `wl_surface.offset` commit-delta hotspot decrement (v5+ non-zero attach raises `invalid_offset`), cursor surface subsurface tree composited at cursor position with parent-relative offsets/stacking and exported as composited shm/solid/dmabuf snapshot via GL FBO readback for dmabuf-containing trees, surface destroy/pointer destroy/client disconnect fallback to the WM/compositor shape cursor; overlay drawn through wlrender output scale/transform projection with premultiplied ARGB blending; parent compositor cursor hidden while effective; exported by `host_cursor_rgba` to image-copy-capture pointer-cursor sessions/paint_cursors; WM gesture shapes (move/resize/etc.) temporarily override the presented cursor and restore the client surface or latest cursor-shape request when released; residual: same-buffer re-attach timing, focus-gated re-enter reuses last client cursor)
- [x] wl_seat touch (parent capability forwarded, wl_touch down/up/motion/frame/cancel + shape/orientation v6+, per-contact surface focus, pointer-button emulation for clients without wl_touch, WM TouchBegin focus, deferred WM touch claim/deliver handshake: bar cells, border ring drag/resize, overview card gestures, sidebar/bottom-bar gestures and root/layer/popup/lock routing; one WM gesture owner with multi-touch native fallthrough, pending/captured cancel pseudo-release, surface destroy/session lock cancellation; pure policy + native headless claim/delivery/drag/cancel tests; UX question documented: release-time focus follows existing press-time/bar-click policy rather than inventing a touch release focus change)
- [x] zwp_pointer_constraints_v1
- [x] zwp_relative_pointer_v1
- [x] zwp_pointer_warp_v1
- [x] zwp_keyboard_shortcuts_inhibit_v1
- [x] zwp_virtual_keyboard_v1
- [x] zwlr_virtual_pointer_v1
- [~] zwp_tablet_v2 and tablet pads. Parent motion follows output scale and transform. DRM maps libinput tool, pad, ring and strip events and dispatches configured pad buttons. The installed libinput lacks the dial getter. Physical devices still need verification.
- [x] wp_cursor_shape, wp_pointer_gestures_v1 (swipe/pinch/hold objects on wl_pointer, v1-v3 gating, focused-pointer routing, parent manager binding + forwarding, host-injected path)
- [x] ext_transient_seat_v1 (empty-capability wl_seat per created seat, ready with global name, global removed on destroy)
- [ ] touchpad hints (wl_touchpad_hints) — no `wl_touchpad_hints` XML/spec exists in installed wayland-protocols 1.45, upstream wlr-protocols or Hyprland protocols (re-checked 2026; touchpad gestures are covered by `zwp_pointer_gestures_v1`, hardware hints by libinput config); not advertised

## Data / clipboard
- [x] wl_data_device_manager (clipboard, primary, DnD basics)
- [x] wp_primary_selection
- [x] ext_data_control_v1
- [x] zwlr_data_control_v1
- [x] wl_drm / linux-dmabuf feedback v4 (linux-dmabuf v4 default + per-surface feedback, render/transfer tranche flags=0 for every importable format/modifier, optional higher-preference SCANOUT tranche with 32-bit packed RGB subset when a scanout device is supplied; wl_drm v2 global advertised when the host actually opened a DRM node, device/format/capabilities events, authenticate->authenticated, create_prime_buffer through the shared dmabuf wl_buffer path; flink create_buffer/create_planar_buffer rejected with a protocol error; native protocol tests seed deterministic formats for headless protocol checks; hardware limits: nested/headless has no KMS scanout device so only the render/transfer tranche is emitted in production and wl_drm stays absent when no DRM node is accessible; DRM-backend scanout-device wiring and multi-plane/KMS hardware paths are TODO(hw))

## Session / idle / power
- [x] ext_idle_notifier_v1, zwp_idle_inhibit_manager_v1
- [x] ext_session_lock (done), zwp_output_power_management
- [x] wlr-gamma-control-unstable-v1 (manager + per-output exclusive control, gamma_size 256, 3x256 uint16 table validation with invalid_gamma, cached table, GLES2 shader gamma LUT applied by the nested/headless scene renderer and restored on control destroy; hardware KMS gamma TODO(hw))
- [~] wp_drm_lease_device_v1. Only kernel-designated non-desktop connectors with a dedicated CRTC and primary plane are eligible. The host withdraws offers on lease, restores them on release and ends leases on seat loss or reprobe. Native tests cover offer refresh, denial and validation. A real lease grant needs KMS testing.
- [x] tearing-control-v1

## Output / presentation
- [x] wp_presentation_time
- [x] zwlr_screencopy_manager_v1 including optional cursor composition for output and region capture. Frames are upright at full pixel density (`capture_output` follows the visible desktop axes regardless of output transform/scale); `capture_output_region` accepts output-local logical regions and rounds them outward to upright pixels.
- [~] ext_image_copy_capture_v1 and ext_image_capture_source_v1. Output frames are upright at full pixel density (`transform(normal)`), including the cursor position, hotspot and buffer in the same upright pixel space. Toplevel frames use logical surface coordinates. Supports shm and importable single-plane dmabuf formats. Damage reports cover the full frame.
- [x] zwlr_output_management_unstable_v1
- [x] zxdg_output_manager_v1
- [x] wp_viewporter
- [x] wp_single_pixel_buffer_v1
- [x] wp_alpha_modifier_v1
- [x] wp_fifo_v1, wp_commit_timing_v1
- [x] wp_content_type_v1
- [x] xdg_toplevel_icon (see xdg-toplevel-icon-v1 above; icon buffers/name and WM queries work and the applied icon is displayed in the bar title cell with title-text fallback)

## WM-facing / workspace
- [x] ext_foreign_toplevel_list_v1
- [x] zwlr_foreign_toplevel_management_v1. WM minimization preserves the taskbar handle for restore.
- [x] ext_workspace_v1 (one group per output, workspaces = instantWM tags 1..20; commit/stop/create/activate/remove; activate switches the WM tag via NetCurrentDesktop; runtime call sites wired: `workspace_snapshot` builds count/active/urgent/names from the selected monitor tag template and is pushed through the default `Backend.sync_workspaces` method from `runtime/events.blood` on state changes plus the `WaylandBackend.sync_ewmh` startup/IPC/monitor tick path with hash-deduped state/name updates; `WlHost.workspaces_sync`/`workspace_set_name` host hooks update bound handles and emit done; native tests cover tag switch active state and tag rename names, pure tests cover TagMask active/urgent/names/icons)
- [ ] hyprland-style global shortcuts (use the freedesktop portal instead)
- [ ] ext_focus_object / focus grab (if standardised)
- [x] security-context-v1 (manager, create_listener validation + metadata single-shot/set/commit errors, listener event source accepts connections directly into the host wl_display and keeps listening after creator disconnect until close_fd hangs up; accepted clients recorded host-side and filtered from the security-context manager plus privileged/control globals including layer-shell, xdg-output, idle-notify and xdg-foreign exporter/importer; sandbox metadata exposed host-side via `WlHost`/C queries `wmwl_security_context_client_meta`/`wmwl_security_context_window_meta`; `WaylandBackend.read_props` carries the presence bitmask + engine/app_id/instance_id into `WindowProps.sandbox`/`Client.sandbox` for Wayland windows, and `Rule.matches_meta` supports explicit `sandbox_engine`/`sandbox_app_id`/`sandbox_instance_id` matchers with unsandboxed clients unaffected; `class`/`instance` do not implicitly fall back to sandbox app_id)

## Rendering
- [x] EGL/GLES2 composition, shm buffers
- [x] dmabuf import (linux-dmabuf) + explicit sync (linux-drm-syncobj)

See the [hardware checklist](docs/BACKLOG.md) and [implementation history](docs/PROTOCOL-HISTORY.md).
