# Historical work queue

Snapshot from earlier audits. See [the current queue](../../BACKLOG.md) before picking work.

## Confirmed UX decisions for the user

- **Hot corners (M8)**: the Rust implementation was janky (slow cursor motion
  at/around a corner caused repeated thrashing). Blood must trigger the corner
  action exactly once on entry and latch until the pointer leaves the corner
  zone (with hysteresis/cooldown if needed), so slow motion or boundary jitter
  cannot re-trigger/oscillate. Regression tests must cover slow movement and
  boundary jitter, and define sane behavior when the pointer starts inside a
  corner. Do not copy Rust's janky semantics. **Implemented**: nested
  activation (20x4) / keep (40x30) hysteresis, latch-per-entry, and startup
  `HotCornerState.Unseen` silent latch until leave + deliberate re-entry; tests
  `hot corner slow motion and boundary jitter cannot thrash`,
  `hot corner startup inside corner latches silently until leave and reentry`,
  native `hot corner at startup inside corner waits for leave and reentry`.

## Rust→Blood parity audit 2 follow-ups

Source: `docs/audits/RUST-PARITY-AUDIT-2.md` (function/behaviour audit at Blood
`d582511`, Rust `dc307359`). Work the high-severity gaps first, each with a
model/runtime regression test; mark UX questions for the user before encoding.

- **Focus transaction layer**: route tag/view changes, unmanage, monitor
  switch and modal state changes through `focus_resolve`/`finalize_view_change`;
  assign `last_client` for `focus_last`; honor `ffm_float` and
  `HoverTrigger::SceneChange` in hover focus and gate monitor selection.
- **Move/drop + edge snap**: port `snap_window_to_monitor_edges`,
  `resolve_move_drop`, `complete_move_drop`, `handle_bar_drop`; give float,
  tiled and title drags one completion path with bar drop, monitor transfer,
  free clamp and snap commit; add destination tests (bar/tag/drop/monitor
  transfer) beyond geometry/cursor tests.
- **Super+client drag parity**: implement thresholded client drag across X11,
  Wayland and DRM; stop the X11 server-side drag bypass; fix the unreachable
  Super+Shift+LMB chord and replace the hard-coded `chord_action` subset.
- **X11 EWMH/ICCCM wave**: root/client properties (`_NET_CLIENT_LIST`,
  `_NET_NUMBER_OF_DESKTOPS`, `_NET_CURRENT_DESKTOP`, `_NET_DESKTOP_NAMES`,
  `_NET_WORKAREA`, `_NET_CLIENT_INFO`, `_NET_WM_DESKTOP` writes), `WM_STATE`
  transitions, `WM_TAKE_FOCUS`, offscreen-parking visibility transactions,
  focus-aware border schemes and X11 session environment export.
- **Overview state/restore**: persist `window_order`, `restore_geometry`,
  `active_window`, `last_pointer_position`; restore geometry on exit; wire
  `overview_confirm` and card gestures/`follow_focus`; avoid emitting real
  focus while hovered.
- **Reload/config effects**: include-aware reload (drop plain `parse_config`
  path), status restart, keyboard-layout init, fonts/colours, UI metric
  resync, EWMH/focus refresh; expose/apply runtime `colors.*`, `keyboard.*`,
  `input.*`, `monitors.*`; use parsed fields (`decor_hints`, `ffm_float`,
  `menu_backend`, animation preview flags, cursor theme/size, per-monitor
  `tag_slots`).
- **Monitor/output application**: Wayland/DRM output-management apply; X11
  mirror/scale/refresh/VRR/lid policy; hotplug monitor metrics; destroyed/
  reconfigured bars on output changes.
- **Keyboard layout**: call backend `set_keyboard_layout` instead of spawning
  `setxkbmap` on Wayland/DRM; init on startup and reload.
- **Wayland input/protocol surface** (progress in `wt/wlinput`): touch
  delivery/capability/focus/pointer emulation, pointer gestures, tablet-v2
  objects/events with parent forwarding + host test path, and the
  text-input-v3 + input-method-v2 state machine (including keyboard grab and
  popup rectangle) are implemented. Remaining: WM touch drag/gesture capture,
  compositing/positioning input-method popup surfaces, DRM/libinput tablet
  devices through tablet-v2, touchpad hints, transient seat (landed),
  remaining globals (`ext_workspace`, gamma, drm-lease, image-copy-capture,
  security-context); finish output-management wiring and toplevel-icon display.
- **Systray/menus/bar**: embedded `StatusNotifierWatcher`, `menu_backend` /
  instantmenu tray host, theme-first icon preference, XEmbed width reservation;
  pointer row selection for in-process choosers and intercept menu spawns on
  IPC `RunAction`; status-click mode reset; per-monitor `tag_slots`.
- **Smaller parities**: size-hint/aspect constraints and `ResizeSelectedAspect`,
  floating snap lifecycle (`change_snap`/`reset_snap`, restore border/geometry),
  sidebar/bottom-bar gestures, hot corners, warp policy, spawn/hook env
  (`DESKTOP_STARTUP_ID`, `INSTANTWM_HOOK_*`, `INSTANTWM_SOCKET`), spawn/tag-slide/
  layout-preview animations with per-effect durations, `--print-config` full
  template, logging.

## Adversarial client robustness wave (X11 done on `wt/advx`; Wayland done on `wt/wladv`)

Dispatch one or more subagents to write small adversarial X11 and Wayland
clients, run them through instantWM Blood on both backends, and harden the WM
wherever it mishandles them. The point is to find gaps in real-client
handling that the normal happy-path apps never exercise.

- **X11 adversarial apps** — **initial wave `wt/advx` (base `98edcdb`) +
  follow-up hardening `wt/advx2` (base `5e6e2b5`)**:
  `testclients/adv_x11.c` + `instantwm/backend/x11/adversarial_x11_tests.blood`
  (2 VM + 15 native Xvfb tests; additional pure helper tests in
  `backend/x11/x11_backend_tests.blood`), findings/evidence in
  [`docs/audits/ADVERSARIAL-X11.md`](../audits/ADVERSARIAL-X11.md). Initial fixes: InputOnly
  MapRequests adopted as tiled/focused clients; dropped-event event-pump
  stalls (`ConfigureNotify`/error/non-owned `MapNotify`/selection bursts,
  measured 3.6 s dialog delay); EWMH mirror property feedback plus
  synchronous property write acks (60-window CPU/unresponsive storm);
  `INT32_MAX`/negative `WM_NORMAL_HINTS` overflow trap in layout; pre-map
  `_NET_WM_STATE_FULLSCREEN` being overwritten back to the work area by the
  visibility transaction. visibility transaction. `wt/advx2` follow-up fixes: `ManagedWins` cap
  128 -> 1024 with warn-once (130-window ConfigureRequest re-assert test);
  `PendingUnmaps` cap 32 -> 256, two-notification retirement and
  destroy/withdraw/map cleanup (34-window hide/destroy storm + self-withdraw
  test); Rust `kill.rs` `CloseGraceful` XKillClient fallback under grab for
  known delete-less protocols (never kills unreadable/missing protocols);
  `sane_floating_spawn_rect` port with `WindowProps.position_explicit`
  (USPosition/PPosition parsing, automatic parent/work-area centering,
  explicit offscreen centering/partial clamp/oversized anchor, saved_float
  recording); incremental EWMH root/per-client property cache (100-window
  test: 2698 ms settle, one-client change 2 sync round trips vs baseline
  208; invalidated on destroy/withdraw/map). Pre-map
  `_NET_WM_STATE_ABOVE`/`BELOW` was checked against Rust and remains
  intentionally ignored on native X11 (documented UX question, no invented
  semantics; `Client.keep_above` hook exists unused); aspect hints/`PAspect`
  were already landed on `wt/hints`; `SizeHints.constrain` hint sanitizing
  landed in `core/types.blood` (`SizeHints.sanitized`). Remaining: residual O(N²) per-map
  layout/spawn animation/bar repaint at very large window counts (EWMH
  property amplification fixed), and UX questions (Rust `"broken"`
  placeholder vs empty title/class; stale title after property deletion;
  override-redirect focus when nothing is selected; whether ABOVE/BELOW
  should map to keep_above/keep_below stacking). Covered cases:
  override-redirect/popups/borderless, InputOnly, min/max/aspect/increment
  hints, 1x1/zero, transient/modal dialogs, missing WM_CLASS/WM_NAME,
  map/unmap/withdraw and destroy races, pre-map fullscreen/maximized/above/
  below, urgency, no-WM_DELETE and WM_TAKE_FOCUS clients, multi-toplevel
  same WM_CLASS/129+ capacity, ARGB/shape, pointer/keyboard/confined grabs,
  self-resize/ignore-ConfigureNotify/configure storms, huge/negative
  geometry, floating spawn centering/clamping, stale/malformed properties
  and bad UTF-8 titles, 100-window EWMH responsiveness.
- **Wayland adversarial clients** — **done on `wt/wladv` (base `3389444`)**:
  `instantwm/wayland_adversarial_tests.c` +
  `instantwm/backend/wayland/adversarial_wayland_tests.blood` (1 VM + 16 native
  headless tests), findings/evidence in
  [`docs/audits/ADVERSARIAL-WAYLAND.md`](../audits/ADVERSARIAL-WAYLAND.md). Covered xdg popups
  (nested grabs/dismissal, invalid positioners, unmapped parent), nested
  subsurfaces and stale role objects, layer-shell anchors/margins/exclusive
  zones/validation/focus handoff, fractional-scale and buffer-scale/transform/
  preferred-scale, input regions, client-destroyed/shared/shrunk/overflowing
  buffers, fifo/commit-timing misuse, dmabuf validation/leaks, pointer
  constraints/locks and relative pointer, shortcuts inhibit, xdg-activation
  reuse/replay/expiry/dead client, configure ack storms/pre-configure commits,
  max/fullscreen races, touch limits/destroy races, transient seat and
  toplevel-icon misuse, disconnect with grabs/selection/locks/touch/drag/tablet,
  malformed output-management requests and fd/resource bounds. Fixed 19
  host/protocol defect groups (subsurface cycle and outliving object UAF, nested
  popup dismissal/grab chain, input regions, shm stride overflow, viewport/
  alpha/fifo/commit-timing errors and timestamp overflow, dmabuf validation,
  mixed pointer constraints, duplicate inhibitor, activation stale slot,
  configure ack ring, fractional/preferred scale, layer overflow/validation,
  transient seat release, output config-head UAF/caps, drag/session-lock
  focus clearing, icon teardown). Open semantic/parity residuals (subsurface
  sync/stacking/input routing, buffer transform rendering, viewport
  out_of_buffer, positioner i32 overflow, xdg-shell v2 reposition, pointer
  constraint activation state, inhibit active/events and menu/overview UX,
  layer strict invalid_size/v1, session-lock client helper) are listed with
  exact locations/proposed fixes in `docs/audits/ADVERSARIAL-WAYLAND.md` §4.
- **Hardening goal**: the WM must not crash, hang, leak, steal focus, lose
  track of a client, misplace borders or leave a client unresponsive when any
  of these misbehaves. Every fix needs a regression test; genuine UX/design
  questions go to the user rather than being encoded in tests.

## Remaining parity / debt

- Wayland adversarial residual semantics/open decisions from `wt/wladv`:
  see `docs/audits/ADVERSARIAL-WAYLAND.md` §4 (subsurface sync/stacking/input
  routing, buffer transform rendering and viewport out_of_buffer, positioner
  i64 clamp, xdg-shell v2 reposition/topmost-popup error, pointer-constraint
  activation/region commit semantics, shortcuts-inhibit active/inactive and
  menu/overview key policy, layer strict invalid_size/global v1, session-lock
  raw client test).
- DRM/KMS hardware verification (`TODO(hw)`: no GPU on this machine; policy
  is tested).
- Unchecked/partial Wayland protocols in `docs/architecture/PROTOCOLS.md` (tablet-v2 DRM
  libinput device wiring + parent path hardware check, input-method-v2 popup
  surface compositing, wlr-gamma-control, wp_drm_lease, touchpad hints,
  ext_image_copy_capture, security-context, WM touch gesture capture).
- TECH-DEBT W6 (structural splits after W4/W5), remaining C-AUDIT waves
  (7+ after wave 6 selection/DnD).
- `blood lint` clusters: 173 `unwired_export` entries and the remaining
  `clone_in_loop` / `empty_catch_swallow` / `silent_catch` batches
  (see `docs/notes/TECH-DEBT.md` Appendix C).
- `STATUS.md`/`docs/architecture/PARITY.md` stale entries once the current wave lands.
