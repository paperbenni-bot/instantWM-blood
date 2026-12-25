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
- [~] xdg-toplevel-drag-v1 (attach/detach, offset-relative-to-geometry surface following with pointer motion, drag-target exclusion, auto-detach on unmap/destroy/source loss/drag end, protocol errors invalid_source/toplevel_attached/ongoing_drag; native roundtrip tests; WM handshake via `WaylandInputPolicy`/`NetWmMoveresize` sentinel: managed floating windows start a FloatDrag (host direct relocation suppressed after ack=1, final drop position saved as floating rect), tiled windows start a `TiledMoveDrag` (host follows pointer with ack=2, drop over a tiled target commits tree insertion/reorder, free drop promotes to floating and persists the rect; ack=0 keeps legacy host direct relocation for unmanaged fallback; cancel on source loss/unmap restores tiled slot or keeps last float position); residual: `xdg_toplevel.move`/`resize` request serial/edge handling remains TODO)
- [x] xdg-output-unstable-v1

## Input
- [x] live `[input.*]` apply: nested Wayland updates parent pointer scroll factor (`wmwl_set_scroll_factor`), DRM reapplies tap/natural-scroll/accel/pointer-accel/left-handed to connected libinput devices (`wmwl_drm_input_devices`/`wmwl_drm_input_config`), X11 stays config-only like Rust; DRM hardware verification TODO(hw)
- [x] wl_seat pointer/keyboard (via parent seat)
- [x] wl_pointer.set_cursor client cursor surfaces (latest enter serial + focus-gated update, `WM_ROLE_CURSOR` with `wl_pointer.error.role` on conflicting roles, null surface hide, hotspot clamping `[0,w-1]/[0,h-1]`, ARGB/XRGB shm + solid + importable dmabuf buffers, buffer_scale/buffer_transform/viewporter source/destination, commit-timing via committed-buffer selection, `wl_surface.attach` x/y and `wl_surface.offset` commit-delta hotspot decrement (v5+ non-zero attach raises `invalid_offset`), cursor surface subsurface tree composited at cursor position with parent-relative offsets/stacking and exported as composited shm/solid/dmabuf snapshot via GL FBO readback for dmabuf-containing trees, surface destroy/pointer destroy/client disconnect fallback to the WM/compositor shape cursor; overlay drawn through wlrender output scale/transform projection with premultiplied ARGB blending; parent compositor cursor hidden while effective; exported by `host_cursor_rgba` to image-copy-capture pointer-cursor sessions/paint_cursors; residual: cursor capture snapshot logical/raw-mode scaling on scale>1/rotated outputs, fractional output scale integer host ABI, same-buffer re-attach timing, WM non-default shape precedence vs client cursor UX, focus-gated re-enter reuses last client cursor)
- [x] wl_seat touch (parent capability forwarded, wl_touch down/up/motion/frame/cancel + shape/orientation v6+, per-contact surface focus, pointer-button emulation for clients without wl_touch, WM TouchBegin focus, deferred WM touch claim/deliver handshake: bar cells, border ring drag/resize, overview card gestures, sidebar/bottom-bar gestures and root/layer/popup/lock routing; one WM gesture owner with multi-touch native fallthrough, pending/captured cancel pseudo-release, surface destroy/session lock cancellation; pure policy + native headless claim/delivery/drag/cancel tests; UX question documented: release-time focus follows existing press-time/bar-click policy rather than inventing a touch release focus change)
- [x] zwp_pointer_constraints_v1
- [x] zwp_relative_pointer_v1
- [x] zwp_pointer_warp_v1
- [x] zwp_keyboard_shortcuts_inhibit_v1
- [x] zwp_virtual_keyboard_v1
- [x] zwlr_virtual_pointer_v1
- [~] zwp_tablet_v2 + tablet pad (manager/seat/tablet/tool/pad/group/ring/strip/dial objects, descriptors, tool axes/tip/buttons/frame, pad button/ring/strip/dial/mode events; parent manager binding + forwarding with group buttons/modes and pending-proximity flush; DRM/libinput tool/pad translation wired into host senders: descriptor type/caps mapping, layout-confined absolute axes, proximity/motion/tip/buttons/frame, pad enter/button/ring/strip/mode, device add/remove cleanup; pure mapping policy + native host-injected DRM event tests; residual: hardware verification TODO(hw), installed libinput lacks dial getter so pad dial remains host-injected only, parent tablet surface-local coordinates assume unscaled host output, `[[tablet_buttons]]` action dispatch from libinput pad buttons not wired)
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
- [~] wp_drm_lease_device_v1 (device global with drm_fd handshake + empty connector list in nested; real connector offers from DRM backend where present; lease request validation empty/duplicate/wrong-device, submit denial via finished, release/destroy paths; wrong-device and duplicate-connector protocol errors tested; DRM lease fd creation/revocation bridge in wayland_drm.c and output handover are TODO(hw) untested)
- [x] tearing-control-v1

## Output / presentation
- [x] wp_presentation_time
- [x] zwlr_screencopy_manager_v1
- [~] ext_image_copy_capture_v1 + ext_image_capture_source_v1 (managers + output and foreign-toplevel capture sources, sessions with buffer_size, shm_format (XRGB8888; ARGB8888 for cursors)/done + stopped, frames with attach/damage validation, buffer-constraint failure, transform/damage/presentation_time/ready, real scene/toplevel pixel readback and 1-frame-constrained sessions; dmabuf_device/dmabuf_format constraints advertised for GL-importable single-plane 32-bit RGB formats and frame capture writes client linux-dmabuf wl_buffers through their EGLImage/FBO; paint_cursors composites the real cursor from the xcursor theme file (fallback bitmap when unreadable) or the effective client cursor snapshot; pointer-cursor session handshake emits live enter/leave/position/hotspot transitions on motion/cursor changes/source updates and exports theme/built-in or ARGB/XRGB shm/solid/dmabuf client cursor pixels at logical surface/tree bounding-box size with clamped hotspot (dmabuf-containing trees rendered through the scene cursor GL path into an offscreen FBO and read back); output paint_cursors skips the manual pass when the client cursor is already in scene readback; remaining optional: full-buffer damage only (no per-region delta), single-plane RGB dmabuf formats only)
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
- [x] zwlr_foreign_toplevel_management_v1
- [x] ext_workspace_v1 (one group per output, workspaces = instantWM tags 1..20; commit/stop/create/activate/remove; activate switches the WM tag via NetCurrentDesktop; runtime call sites wired: `workspace_snapshot` builds count/active/urgent/names from the selected monitor tag template and is pushed through the default `Backend.sync_workspaces` method from `runtime/events.blood` on state changes plus the `WaylandBackend.sync_ewmh` startup/IPC/monitor tick path with hash-deduped state/name updates; `WlHost.workspaces_sync`/`workspace_set_name` host hooks update bound handles and emit done; native tests cover tag switch active state and tag rename names, pure tests cover TagMask active/urgent/names/icons)
- [ ] hyprland-style global shortcuts (use the freedesktop portal instead)
- [ ] ext_focus_object / focus grab (if standardised)
- [x] security-context-v1 (manager, create_listener validation + metadata single-shot/set/commit errors, listener event source accepts connections directly into the host wl_display and keeps listening after creator disconnect until close_fd hangs up; accepted clients recorded host-side and filtered from the security-context manager plus privileged/control globals including layer-shell, xdg-output, idle-notify and xdg-foreign exporter/importer; sandbox metadata exposed host-side via `WlHost`/C queries `wmwl_security_context_client_meta`/`wmwl_security_context_window_meta`; `WaylandBackend.read_props` carries the presence bitmask + engine/app_id/instance_id into `WindowProps.sandbox`/`Client.sandbox` for Wayland windows, and `Rule.matches_meta` supports explicit `sandbox_engine`/`sandbox_app_id`/`sandbox_instance_id` matchers with unsandboxed clients unaffected; `class`/`instance` do not implicitly fall back to sandbox app_id)

## Rendering
- [x] EGL/GLES2 composition, shm buffers
- [x] dmabuf import (linux-dmabuf) + explicit sync (linux-drm-syncobj)

Note: DRM/KMS hardware paths remain TODO(hw) until tested on a machine with a GPU.

## Nested output rendering projection (branch `wt/wlrender`)
- `wl_output` mode stays the configured raw resolution (`WmwlOutput.w/h`),
  while logical geometry is Rust `OutputHeadConfiguration::logical_size`:
  `wl_output_transform` swaps width/height for 90/270/flipped-90/270 and
  divides by integer output scale with ceil (`output_logical_size` in
  `backend/monitor_policy.blood`). `BackendOutput.rect` / `WmwlScreen` report
  logical size; `WaylandBackend.apply_monitor_config` projects raw mode,
  refresh, position, transform and scale through `wmwl_apply_output_config`
  and syncs the nested host EGL window.
- The nested/headless GLES2 renderer maps logical WM scene coordinates to the
  raw mode-sized framebuffer through the output transform inverse and integer
  scale (`wmwl_transform_point` / `output_logical_to_raw` in
  `wayland_core.c`); scene quads (layers, toplevels, popups, borders, bars,
  lock surfaces) and their texture UVs all follow the rotation/flip/flip
  rotation. Host pointer and touch events invert the same projection into
  root logical coordinates. All 8 transforms + scale 2 verified by native
  pixel/pointer tests (`wayland_render_tests.c`); normal scale 1 path is
  unchanged. Residual: fractional scale is rounded to an integer in the host
  ABI; `xdg-output` logical_size still sends raw `h->width/h->height`
  (`wayland_desktop_ext.c` unowned); captures/screencopy report raw
  framebuffer pixels (image-capture `transform` event still `normal`).
  Client cursor surfaces are implemented on `wt/cursor` (see the
  `wl_pointer.set_cursor` entry and the client cursor section below): the
  overlay follows this same output scale/transform projection and exports a
  logical-resolution snapshot to capture alongside the compositor shape cursor;
  dmabuf-backed cursor buffers/trees are read back through the same GL cursor
  path (`wt/capcursor`).
- `wp_viewporter`/`single-pixel`/`alpha` compose with buffer transform;
  `wl_surface.set_buffer_transform` now rotates/swaps rendered content and
  logical fallback size in the renderer (all 8 transforms including
  non-square buffers; tested natively). `wayland_surface.c`
  `surface_logical_w/h` now applies the same 90/270/flipped swap (before
  buffer-scale division) to WM geometry when the client sets no xdg window
  geometry (fixed on `wt/proto4`; explicit xdg window geometry still wins).
- `MirrorProjection` (`backend/monitor_policy.blood`) ports Rust
  `render/mirror.rs`: `mirror_projection_fit` contain/cover ratio/round/
  centered offsets, `mirror_projection_fit_rotated` transformed sizes, and
  `unproject` rejecting contain bars. The renderer mirror path
  (`wmwl_set_output_mirror`, forwarded from Wayland `apply_monitor_config`
  when a distinct source head exists) letterboxes contain or crops cover
  with source-content clipping; native pixel tests verify both fits and
  off-content clipping. Single nested host has one head so a distinct mirror
  source is not configurable in nested mode; DRM hardware mirror TODO(hw).
- `zwlr_screencopy_manager_v1` captures the raw composited framebuffer
  (projected output pixels) with mode dimensions; `ext-image-copy-capture`
  continues to advertise raw mode dimensions and sends `transform(normal)`
  (per-region logical mapping and output transform metadata remain
  pending in unowned capture files).

## Extra protocol notes

- `ext_workspace_v1` runtime sync: `workspace_snapshot(CoreState)` derives the
  workspace count/names from the selected monitor's tag template (display
  label = configured tag name, or icon when `tags.show_icons` is set), active
  bits from `Monitor.selected_tags` and urgent bits from urgent clients' tag
  masks (scratchpad bit stripped), preserving the host's stable `tag-N` ids and
  single group/output mapping. `runtime/events.blood` calls the default
  `Backend.sync_workspaces` on state changes; `WaylandBackend.sync_ewmh` also
  syncs state/names from the EWMH snapshot so startup, IPC tag renames and
  monitor tick reconciliation reach ext-workspace clients without touching
  `runtime/runtime.blood` or `runtime/loop.blood`. `activate` still commits to
  `WM_CLIENT_MSG_WORKSPACE_ACTIVATE` -> `ClientMsgKind.NetCurrentDesktop`;
  `create_workspace`/`remove` host behavior is unchanged and still covered by
  the lifecycle test. Tests: `backend/protocol_tests.blood` (pure snapshot
  state/urgent/rename/icon + native runtime tag-switch/rename via a fresh
  ext-workspace client query) and existing `wayland ext-workspace lifecycle,
  activation and sync`.

- `xdg-toplevel-drag-v1` lives in `wayland_desktop_ext.c` with small hooks in
  `wayland_data.c`, `wayland_surface.c`, `wayland_xdg.c`,
  `wayland_toplevel_ext.c` and `wayland_core.c`. `get_xdg_toplevel_drag`
  reserves a `wl_data_source` (duplicate reservations, selection use and
  reserved-source `set_selection` raise `invalid_source`), `attach` enforces
  one attached toplevel (`toplevel_attached`) and stores the offset relative to
  the toplevel's window geometry, and `destroy` rejects an ongoing/not-ended
  drag (`ongoing_drag`). While the source's drag is active the attached mapped
  toplevel follows the pointer at `pointer - offset` (renderer still applies
  `set_window_geometry`), is excluded from drag-target hit testing (its
  subsurfaces included), and detaches automatically on unmap/destroy, drag end
  or source loss. Native tests in `wayland_more_protocol_tests.c` cover target
  exclusion (the window underneath receives `wl_data_device.enter`), pointer
  following, auto-detach/reattach after `wmwl_unmap`, final position after
  drop, and all four protocol-error constraints. Remaining gap: positioning is
  host-side only, so the WM layout model is not updated (tiled windows can be
  reconfigured back by layout; no floating promotion/persisted move result) and
  `xdg_toplevel.move`/`resize` request serials are still TODO.
  `xdg_toplevel.move`/`resize` request serials are still TODO. Update
  (`wt/wltouch`): when `WaylandInputPolicy` enables the WM handshake the host
  emits a `WM_CLIENT_MSG_NET_WM_MOVERESIZE` event with sentinel direction
  `0x100` carrying the attach offsets; Blood acknowledges mode 1 (managed
  float drag, host suppresses direct `sx/sy` relocation and Configures drive
  the persisted floating rect), mode 2 (tiled move/reorder preview, host still
  follows the pointer, free drops promote to floating and persist the rect),
  or mode 0 (legacy direct fallback for unmanaged windows). Drop/cancel
  pseudo-button releases (253/254) finish the runtime drag; auto-detach on
  unmap/destroy/source loss emits cancel 254 and the runtime restores a tiled
  source or persists the last float rect. Native handshake test:
  `wayland xdg toplevel drag handshake suppresses host relocation after ack`;
  runtime tests cover float persist, tiled free-drop promotion and tiled
  target reorder. Residual remains `xdg_toplevel.move`/`resize` serials.

- `wl_drm` / linux-dmabuf feedback v4: `wayland_dmabuf.c` sends v4 default and
  per-surface feedback (`format_table`, `main_device`, tranche target/formats/
  flags/done, `done`); per-surface feedback currently shares the default table
  and naturally becomes inert after surface destruction (no further events).
  The render/transfer tranche uses `flags = 0` and all probed/importable
  entries; if `dmabuf_scanout_device` is set a `SCANOUT` tranche with the
  32-bit packed RGB subset is emitted first (native test injects a synthetic
  scanout device to verify ordering/targets/indices). Production nested/headless
  hosts have no KMS scanout device, so only the render/transfer tranche is
  emitted; real DRM scanout-device wiring and hardware KMS import paths remain
  TODO(hw). `wl_drm` v2 is created only when the host successfully opened a DRM
  node (`drm_fd >= 0`), exposes `device`, unique `format` events,
  `capabilities(PRIME)`, replies `authenticated` to `authenticate`, and wraps
  `create_prime_buffer` fds in the same `WmwlBuffer`/dma-buf import path as
  linux-dmabuf (flink requests raise a protocol error). Headless protocol tests
  force-enable the global with a synthetic device and seed deterministic
  linear formats (ARGB8888/XRGB8888/RGB565) so table/tranche/wl_drm behavior is
  checked even without GPU/EGL dma-buf import; existing import checks still
  compare every advertised entry against `eglCreateImageKHR` where available.
  Hardware note: on a host with no accessible DRM device, `wl_drm` is not
  advertised and linux-dmabuf v4 (or v3 format fallback) remains the path.

- XWayland XWM `_NET_WM_MOVERESIZE`: `wayland_xwayland.c` now interns and
  advertises `_NET_WM_MOVERESIZE` in root `_NET_SUPPORTED` and decodes client
  messages on X11 windows into `WM_CLIENT_MSG_NET_WM_MOVERESIZE` (signed root
  x/y, direction, button), translated by `backend/wayland.blood` to
  `ClientMsgKind.NetWmMoveresize` so the existing runtime CSD edge-grip drag
  path (directions 0..8, invalid/fullscreen ignored, button 0->left) starts
  move/resize drags for XWayland clients (xterm/CSD apps). Pure translation
  test plus native XWayland client-message test (supported atom + runtime
  drag start/cancel).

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
  `WlHost.toplevel_icon_name/size/pixels`. `WaylandBackend.read_props` reads
  the applied icon into `WindowProps.icon` (adopted into `Client` and updated
  or cleared by property notifications); `bar_runtime.blood` passes per-title
  icons to `paint_snapshot_with_icons`, which scales/resamples a valid icon to
  the bar height and emits a `PaintList.Blit` before the title text. Both
  X11 (`wm_draw_image`) and Wayland (`wmwl_draw_image`) already blit
  `PaintItem.Blit`; absent, cleared or malformed icons render the existing
  title text unchanged. Headless native tests assert the real applied icon
  pixels land in the bar title cell and disappear after clearing.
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
  (so down/motion/up/cancel/frame all reach clients). Session lock cancels
  sequences. `wt/wltouch` ports compositor touch capture: in WM mode the host
  defers each contact on bar/border/overview/root chrome and pushes a
  `TouchBegin` event; `WaylandInputPolicy` (new `WlInputHost` extern service)
  exposes the pending hit and returns deliver/consumed/captured verdicts
  through `Backend.touch_pending`/`touch_verdict`. Captured contacts emit
  pseudo pointer motion and release codes 251 (up) / 252 (cancel) so existing
  drag/gesture state machines run; extra contacts see `other_claimed` and stay
  native; layer/popup/lock and client interior contacts deliver native touch
  or pointer-button emulation unchanged. UX question (not invented): release
  focus stays on the existing press-time/bar-title click policy; whether touch
  release should focus the drop target is left for product decision.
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
  `wt/wltouch` wires DRM libinput tablet tool/pad events through the same host
  senders (`wayland_drm.c` tool/pad registration, type/capability translation,
  layout-confined axes, proximity/tip/button/frame and pad enter/button/ring/
  strip/mode; libinput has no dial getter so dial stays host-injected) and
  adds pure `backend/tablet_policy.blood` tests plus a native injected
  tablet-v2 DRM test. Parent forwarding now carries pad group buttons/modes
  and flushes pending proximity on frame. Hardware verification remains
  TODO(hw); WM `[[tablet_buttons]]` actions from libinput pad buttons remain
  unwired.
- `wlr_gamma_control_manager_v1`/`wlr_gamma_control_v1` live in
  `wayland_gamma.c`. A control receives `gamma_size` (256), validates the fd
  as exactly `3 * 256` little-endian `uint16_t` entries (protocol error
  `invalid_gamma` otherwise), caches the table and applies it through a GLES2
  LUT in the shared scene shader; a second control on the same output gets
  `failed`; destroying the control restores identity. Controls validate that
  the passed wl_output is a live resource of this host, and clients binding
  output/manager later still observe the exclusive failure. Queries:
  `WlHost.gamma_active/gamma_table`.
- `wp_drm_lease_device_v1` lives in `wayland_drm_lease.c` with hardware
  helpers in `wayland_drm.c`. Nested hosts advertise the device with no
  connectors (the handshake still sends a DRM node fd when one is open);
  DRM connectors are offered where the DRM backend has them. Requests reject
  empty/duplicate/wrong-device requests with protocol errors and receive
  `finished` when no lease can be granted; device release sends `released`.
  Native tests cover empty-list nested handshake, test connector offers,
  denial via `finished`, release, empty-lease error, wrong-device and
  duplicate-connector errors. Real `drmModeCreateLease` object-set
  creation/revocation is compiled but TODO(hw) / unverified and
  active-output handover is not implemented.
- `ext_image_copy_capture_manager_v1` plus output and foreign-toplevel source
  managers live in `wayland_image_capture.c`. Sessions advertise
  `buffer_size`, `shm_format(XRGB8888/ARGB8888)`, and — when EGL reports
  dma-buf import support — `dmabuf_device` plus `dmabuf_format` entries for
  importable single-plane 32-bit RGB formats (alpha formats for cursor
  sessions), then `done`; output frames copy the composited scene readback,
  foreign-toplevel frames render only that surface tree, and frames validate
  attached buffers (shm or linux-dmabuf, wrong size/format -> `failed
  (buffer_constraints)`). Dmabuf frames are rendered into the client buffer's
  EGLImage through an offscreen FBO (verified headlessly with a DRM dumb
  buffer exported as a dma-buf). Frames send `transform(normal)`, full-buffer
  `damage` (per-region deltas are an optional optimisation, not
  implemented), `presentation_time` then `ready`; destroying a captured
  toplevel stops its sessions. With `options.paint_cursors`, output and
  toplevel frames alpha-composite the real cursor image (xCursor theme pixels
  read from `$XCURSOR_THEME`/`XCURSOR_PATH` with the built-in glyph as the
  unreadable-theme fallback) at pointer-hotspot coordinates. Pointer-cursor
  sessions implement `get_capture_session` and emit live
  enter/leave/position/hotspot transitions when the pointer moves, the cursor
  changes or the source updates, and capture the same theme/fallback cursor
  pixels; headless tests cover theme pixels, paint_cursors, live motion/leave
  and shm+dmabuf frames. When a client cursor surface is effective
  (`wl_pointer.set_cursor`), `host_cursor_rgba` exports its committed
  ARGB/XRGB shm, single-pixel or importable dmabuf buffer/tree at logical
  surface size (applying buffer_transform/buffer_scale/viewporter
  source/destination and clamped logical hotspot; dmabuf-containing trees are
  rendered through the scene cursor GL path into an offscreen RGBA FBO and
  read back, preserving premultiplied alpha and child stacking); set_cursor/
  commit/destroy/pointer-disconnect trigger live cursor session
  enter/leave/hotspot updates, explicit NULL or bufferless hides emit leave,
  and output frames (whose scene readback already includes the client cursor
  overlay) avoid double-compositing under `paint_cursors`; nested tests in
  `wayland_cursor_tests.c` cover client cursor export + cursor session +
  paint_cursors + buffer_scale snapshot + dmabuf cursor export/session frames
  (shm and dmabuf targets), mixed shm/solid/dmabuf cursor trees, alpha/scale/
  transform/viewporter, unsupported dmabuf rejection and buffer cleanup
  (capture coordinates remain logical/raw-mode, so scale>1/transformed output
  capture is still the wlrender residual).
- `wp_security_context_manager_v1` lives in `wayland_security_context.c`.
  `create_listener` validates a listening socket + valid close_fd and owns
  them; metadata setters are single-shot; `commit` starts an event-loop
  source accepting connections with `wl_client_create` on the host display.
  Accepted clients are tagged with the committed metadata (host-side query:
  `wmwl_security_context_accepted/clients` and metadata
  `wmwl_security_context_client_meta`/`wmwl_security_context_window_meta`,
  returning a presence bitmask 1=sandbox_engine, 2=app_id, 4=instance_id plus
  NUL-terminated strings) and the display global filter hides the
  security-context manager, data-control, screenshot/image-capture,
  session-lock, output-management, input-method, virtual-input, gamma,
  DRM-lease, workspace, foreign-toplevel control, layer-shell, xdg-output,
  idle-notify and xdg-foreign exporter/importer globals. (Design choice:
  layer-shell and xdg-foreign are blocked like sway/labwc's privileged list
  because sandboxed clients should not impersonate panels or import/export
  other clients' surfaces; normal wl_data_device clipboard/primary/DnD,
  text-input, cursor-shape, xdg-decoration and activation remain available.)
  The listener survives creator disconnect and stops when close_fd hangs up.
  Tests verify filter lists, metadata query by client index and by sandboxed
  window id, unsandboxed windows reporting 0, and metadata persistence.
  WM-side policy wiring (`backend/wayland.blood` + `wm/manage.blood` +
  `wm/rules.blood`) queries `wmwl_security_context_window_meta` in
  `WaylandBackend.read_props`, stores the presence-tracked
  `SandboxMeta` (`sandbox_engine`/`app_id`/`instance_id`) on
  `WindowProps`/`Client`, refreshes it on property notifications, and
  matches explicit `Rule.sandbox_engine`/`sandbox_app_id`/
  `sandbox_instance_id` matchers (no implicit app_id→class fallback).
  Unsandboxed clients report an empty `SandboxMeta` and keep identical rule
  behaviour.
- Touchpad hints (`wl_touchpad_hints` or similar) were re-checked against
  the installed wayland-protocols 1.45 and the upstream Hyprland/wlr-protocols
  protocol directories (2026): no such XML/spec exists, only compositor
  config keys; no global is invented. Use `zwp_pointer_gestures_v1` for
  touchpad gestures and `libinput` configuration for hardware hints.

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
  parent is reconfigured or the text input's cursor rectangle changes, hidden
  when the popup commits a null buffer and shown again when re-attached, and
  removed with their input method or surface. Native tests cover initial
  placement, rectangle update reposition, null-buffer commit hide/show and
  deactivate hide.

## Adversarial protocol hardening notes (wt/wladv, base 3389444)

The adversarial Wayland wave (`docs/ADVERSARIAL-WAYLAND.md`) tightened
validation and lifetime handling without changing advertised interfaces except
`wl_compositor` (now v6, adds `preferred_buffer_scale/transform`):

- `wl_subcompositor.get_subsurface` rejects parent cycles (`bad_parent`);
  outliving `wl_subsurface` objects become inert when their surface dies.
  Synchronized commit semantics and `place_above/place_below` stacking remain
  open (see report §4 item 1).
- `xdg_popup.grab` requires a non-zero current input serial, supports nested
  parent-popup grabs with grab restoration, and popup-tree dismissal is
  recursive; `wt/proto4` added `not_the_topmost_popup` on `xdg_popup.destroy`,
  fixed `xdg_popup.reposition` `repositioned`-before-`configure` ordering and
  positioner validation, and implemented version-gated `configure_bounds`
  (v4) / `wm_capabilities` (v5). Reposition/reactive resend (v3) and those
  v4/v5 events are reachable: `wayland_core.c` advertises `xdg_wm_base` v5.
- `wl_surface.set_input_region` is double-buffered and honored by hit testing;
  empty regions click through to lower surfaces; contradictory regions use
  bounded int64 math.
- `wl_shm` buffers reject 64-bit stride overflow and dimensions beyond
  8192/pixel cap; `linux-dmabuf` rejects missing planes and oversized
  dimensions before import; viewport/alpha/fifo/commit-timing objects post
  `no_surface`/`surface_destroyed` after surface death; commit-timing validates
  `tv_nsec`, duplicate timestamps and saturates huge deadlines; fifo/commit
  manager duplicate errors verified.
- `wp_pointer_constraints_v1` enforces one constraint per surface and keeps
  defunct constraint objects client-destroyable; `wt/proto4` added the
  activation state machine (locked/confined emitted only after focus/pointer
  enter and region containment with protocol-permitted warp), double-buffered
  `set_region` on commit for non-NULL regions, oneshot defunct handling and
  `unlocked`/`unconfined` on deactivation/surface destroy. Residual: NULL
  `set_region` clear is applied immediately for legacy test compatibility
  (report §4 item 6).
- `zwp_fractional_scale_v1` rejects duplicate objects; wheel/pointer/seat
  untouched. `wp_viewporter` source origin/negative checks and state removal on
  object destroy fixed; `wt/proto4` added commit-time `out_of_buffer` (source
  outside the transformed/scaled non-NULL buffer) and `bad_size` for fractional
  source width/height without destination size, preserving reset semantics.
- `xdg_toplevel_icon_v1`, `ext_transient_seat_v1`, `xdg_activation_v1`,
  `zwp_keyboard_shortcuts_inhibit_v1`, layer-shell validation/arithmetic and
  `wlr-output-management-unstable-v1` config-head lifetime fixed as detailed in
  the adversarial report. `wt/proto4` also rejects xdg-activation token
  `commit`/setters after commit with `already_used`, validates positioner
  arithmetic in int64 with clamped outputs (`wayland_xdg.c` +
  `backend/wayland.blood`), double-buffers layer-shell `set_layer` on commit,
  and sends the shortcuts-inhibitor `active` event on creation.

## Protocol semantic residuals wave (`wt/proto4`, base `4eb4e1c`)

Files owned/edited: `wayland_surface.c`, `wayland_desktop_ext.c`,
`wayland_xdg.c`, `wayland_desktop.c`, `wayland_extra.c`,
`wayland_input_ext.c`, `backend/wayland.blood`,
`wayland_more_protocol_tests.c`, `backend/protocol_more_tests.blood`, docs.
No unowned files (`wayland_host.h`, `wayland_core.c`, `wayland_input.c`,
`wayland_render.c`, `wayland_hostwin.c`, etc.) were changed.

- **Buffer-transform logical geometry (fixed):** `surface_logical_w/h` swap
  `bw/bh` for transforms 1/3/5/7 before dividing by buffer scale when no xdg
  window geometry is set; explicit geometry remains authoritative. Tested
  live over 90/270/flipped and 180/invalid transforms, scale 2 and geometry
  override (`wmwl_test_logical_transform`).
- **Viewport validation (fixed):** commit-time validation in
  `wayland_desktop_ext.c` posts `wp_viewport.bad_size` for fractional
  source width/height without destination, `out_of_buffer` when the source
  rectangle exceeds the non-NULL buffer extent after buffer transform/scale
  (including when a smaller buffer is later attached), never checks NULL
  buffers, and preserves viewport-destroy reset semantics. Tested live with
  valid/fractional-with-destination states and protocol-error cases that each
  run on a fresh client.
- **Positioner overflow (fixed):** C `positioner_geometry`/`positioner_solve`
  and Blood `xdg_positioner_geometry`/`xdg_positioner_solve` use int64
  intermediates and clamp outputs to int32; solve keeps width/height >= 1 and
  `popup_place`/`popup_configure_send` clamp frame coordinates/sizes (safe
  int64 addition for `popup_x/y + parent sx/sy`). Native cross-check grid
  extended to INT32_MIN/MAX anchor/offset/size/target values (1296 cases) plus
  live extreme popup configure tests.
- **xdg-shell v2+ (v5 advertised):** `not_the_topmost_popup` now
  rejects `xdg_popup.destroy` while any child popup exists (posted on the
  client's `xdg_wm_base` object), tested natively; `xdg_popup.reposition`
  validates the positioner/mapped state and emits `repositioned` before
  `xdg_popup.configure` and `xdg_surface.configure`; reactive resend is
  gated to v3; `configure_bounds` (v4, output logical bounds) and
  `wm_capabilities` (v5, maximize/fullscreen/minimize; window_menu omitted
  while `show_window_menu` is a no-op) are emitted before `xdg_toplevel.configure`
  when the resource version permits. **Core bump applied:** `wayland_core.c` creates `xdg_wm_base` at version `5`, so
  v3 reposition/repositioned and v4/v5 events are reachable and tested.
- **Layer-shell (v4 advertised):** `set_layer` is now double-buffered
  (side table in `wayland_desktop.c`, applied by `layer_surface_commit` from
  `wayland_surface.c` on commit; mapped surfaces move between layer lists and
  re-place). **Core bump applied:** `wayland_core.c` creates
  `zwlr_layer_shell_v1` at version `4`, so real `set_layer` (since 2) is
  accepted. The native test exercises the same handler
  via `wmwl_test_layer_set_layer_request` at v1 and via the real opcode once
  `ls_ver >= 2`. `set_size(0, h)` leniency for existing clients/instantmenu is
  deliberately preserved (strict `invalid_size` is a documented UX policy
  choice, not changed here).
- **Pointer constraints state machine (mostly fixed):** per-constraint linked
  state (private to `wayland_input_ext.c`, no host header changes) defers
  `locked`/`confined` until the constraint surface is the focus target with
  pointer focus and the pointer is inside the region (warping inside a
  non-empty region is allowed by the protocol and keeps the activation
  guarantee); active constraints deactivate on focus/pointer loss or region
  change with `unlocked`/`unconfined`; oneshot constraints become defunct and
  can be replaced, persistent ones may reactivate; `set_region` (non-NULL) is
  pending until `wl_surface.commit` via `pointer_constraint_commit`; surface
  destruction emits `unlocked`/`unconfined` and keeps the resource inert for
  later destroy. Residual: `set_region(NULL)` clears immediately (not on next
  commit) to preserve the existing adversarial regression that sends
  `set_region(NULL)` without a commit; `set_cursor_position_hint` remains
  stored but not double-buffered/warped.
- **Shortcuts-inhibit (partial):** emits `active` on inhibitor creation
  (matching Rust `WaylandState::new_inhibitor`); no `inactive` event is emitted
  because the host has no recovery/user-deactivation path that restores
  shortcuts while the resource lives (focus loss/surface destruction do not
  emit `inactive` per protocol); the single logical seat ignores the `seat`
  argument. Existing menu/overview shortcut-suppression policy unchanged (open
  UX question).
- **xdg-activation (fixed):** second `commit`, and `set_serial`/`set_app_id`/
  `set_surface` after commit, post
  `xdg_activation_token_v1.already_used` (matching Smithay/Rust behavior),
  tested for all four request kinds.
- **Tests:** 9 new native tests in `backend/protocol_more_tests.blood` (8
  semantic cases + positioner extreme cross-check) all pass; existing
  `backend/wayland_tests.blood` 135/135 and
  `backend/adversarial_wayland_tests.blood` 17/17 still pass. Full suite
  results and failing-before evidence are recorded in
  `docs/QA-FINDINGS-WL2.md`.


## Subsurface/cursor/session-lock residual wave (`wt/proto5`, base `3453c51`)

- `wayland_surface.c` now caches synchronized-subsurface commit state using
  the recursive Wayland/Smithay sync rule and applies it with parent state;
  desync commits apply immediately; `set_position`/child addition and
  `place_above`/`place_below` order apply on parent commit. Children can be
  below the parent; draw and hit testing consume the committed order.
- `wayland_core.c` recursive subsurface hit testing intersects per-surface
  input regions with parent-relative coordinates and root clipping, returns
  the actual hit surface for pointer/touch focus/client dispatch while
  `window_at` returns the root id, and unique subsurface ids keep per-contact
  touch state resolving. `wayland_input.c` routes surface-local pointer
  coordinates through surface origins; unowned touch/tablet consumers use
  synced child origins.
- `wayland_surface.c`/`wayland_input.c`/`wayland_hostwin.c`/`wayland_render.c`:
  cursor attach x/y (`wl_surface.offset`) commit delta decrements the active
  cursor hotspot; cursor surface trees render at cursor position in committed
  stack order with child offsets and export composited shm/solid snapshots.
- `ext_session_lock_v1` destruction orders are covered by a raw-proxy native
  regression (lock-surface role destroy, surface-then-role, lock destroy, client
  disconnect) verifying lock focus/session state clears safely.
- Remaining residuals/UX: dmabuf cursor capture export was closed on
  `wt/capcursor` (below); logical cursor-session capture snapshots on
  scale>1/rotated outputs (same as wlrender); same-buffer cursor re-attach
  frame timing; WM non-default shape vs client cursor precedence; focus
  re-enter re-showing last client cursor; WM touch-capture mode auto-delivery
  for subsurface-of-toplevel hit targets; non-cursor WM-managed attach x/y
  relocation.

Validation (`wt/proto5`): `blood check` ok; release build ok; full VM
picked=1518 executed=979 passed=979 refused=539 0 failures; full native
release under Xvfb picked=1518 executed=1506 passed=1506 refused=12 0
failures. Failing-before log `/home/benjamin/stuff/.tmp/proto5-failing-before.log`.

## dmabuf cursor capture/export wave (`wt/capcursor`, base `b2b003f`)

- `host_cursor_rgba` now exports dmabuf-backed client cursor buffers and
  cursor surface trees containing dmabuf nodes (mixed with shm/solid children)
  at logical tree size with clamped hotspot. Trees with any visible dmabuf
  node are rendered through `capture_cursor_tree_rgba` in `wayland_render.c`
  using the same `draw_cursor_surface_tree` GL path as the scene (premultiplied
  `GL_ONE/GL_ONE_MINUS_SRC_ALPHA`, buffer_scale/buffer_transform/viewporter
  source+destination, alpha modifier, child offsets/stacking, opaque XRGB draw
  modes), read back with `glReadPixels` into top-down RGBA; shm/solid-only
  trees keep the direct software export. Unsupported dmabuf formats/modifiers
  fail creation/export without crashing (dead buffer attach is inert; shape
  cursor fallback remains when the client cursor is cleared/destroyed), and
  buffer/surface destroy frees EGLImages/textures with no `WmwlBuffer` leaks.
- `ext-image-copy-capture` pointer-cursor sessions inherit dmabuf export
  through `host_cursor_rgba`; live enter/leave/position/hotspot updates,
  constraint size changes and both shm and dmabuf frame targets are covered.
- Tests: `wayland_cursor_tests.c` / `backend/wayland_cursor_tests.blood` add
  `wayland dmabuf client cursor exports pixels and capture frames` and
  `wayland dmabuf client cursor composites mixed subsurface tree` (existing 7
  cursor tests still pass; targeted cursor suite 39/39). Failing-before:
  disabling `capture_cursor_tree_rgba` failed both new tests (log
  `/home/benjamin/stuff/.tmp/capcursor-failing-before.log`).
- Validation (`wt/capcursor`): `blood check` ok; release build ok; full VM
  picked=1533 executed=989 passed=989 refused=544 0 failures; full native
  release under Xvfb picked=1533 executed=1519 passed=1519 refused=15 0
  failures (3 concurrent shared-store superseded refusals; logs
  `/home/benjamin/stuff/.tmp/capcursor-{vm,native}-full.log`).
- Residual/UX: cursor capture snapshots/hotspots/positions remain logical and
  raw-oriented on scale>1/rotated outputs (unchanged wlrender policy);
  fractional output scale integer host ABI; same-buffer cursor re-attach frame
  timing; WM non-default shape vs client cursor precedence; focus re-enter
  reuses last client cursor; non-opaque solid cursor software export retains
  its existing premultiply behavior while mixed dmabuf trees use the scene GL
  path; unsupported dmabuf cursor buffers export/draw nothing rather than
  substituting a shape cursor while the client cursor is active.
