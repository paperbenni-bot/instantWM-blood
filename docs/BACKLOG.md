# Queued work

## Rust→Blood parity audit 2 follow-ups

Source: `docs/RUST-PARITY-AUDIT-2.md` (function/behaviour audit at Blood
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

## Adversarial client robustness wave (queued after the current worktrees land)

Dispatch one or more subagents to write small adversarial X11 and Wayland
clients, run them through instantWM Blood on both backends, and harden the WM
wherever it mishandles them. The point is to find gaps in real-client
handling that the normal happy-path apps never exercise.

- **X11 adversarial apps** (build in a scratch dir, run under X11 in Xvfb and
  nested XWayland): override-redirect popups/tooltips/menus and borderless
  windows, input-only windows, windows with min/max/aspect/size-increment
  hints, transient-for dialogs and modal windows, zero/1x1 size windows,
  clients that ignore ConfigureNotify (ICCCM negotiation), map/unmap/withdraw
  storms, pre-map `_NET_WM_STATE` (fullscreen/maximized/above/below),
  urgency hints, clients without `WM_DELETE_WINDOW`, multiple top levels in
  one process / same WM_CLASS, missing WM_CLASS or WM_NAME, ARGB/shape
  clients, pointer/keyboard grabs and confined pointers, `WM_TAKE_FOCUS`
  clients, clients that resize themselves while tiled.
- **Wayland adversarial clients**: xdg popups with grabs, repositioning and
  constraint violations, nested subsurfaces, layer-shell surfaces with
  exclusive zones/margins/all four anchors/resizes, fractional-scale and
  buffer-scale changes, client-destroyed buffers on commit, fifo/commit
  timing misuse, dmabuf imports with odd formats/modifiers, pointer
  constraints/locks and relative pointer, keyboard-shortcuts inhibit,
  xdg-activation token reuse, clients that commit before configure,
  multiple seats/touch, xdg-toplevel-icon and transient seat misuse.
- **Hardening goal**: the WM must not crash, hang, leak, steal focus, lose
  track of a client, misplace borders or leave a client unresponsive when any
  of these misbehaves. Every fix needs a regression test; genuine UX/design
  questions go to the user rather than being encoded in tests.

## Remaining parity / debt

- DRM/KMS hardware verification (`TODO(hw)`: no GPU on this machine; policy
  is tested).
- Unchecked/partial Wayland protocols in `PROTOCOLS.md` (tablet-v2 DRM
  libinput device wiring + parent path hardware check, input-method-v2 popup
  surface compositing, wlr-gamma-control, wp_drm_lease, touchpad hints,
  ext_image_copy_capture, security-context, WM touch gesture capture).
- TECH-DEBT W6 (structural splits after W4/W5), remaining C-AUDIT waves
  (7+ after wave 6 selection/DnD).
- `blood lint` clusters: 173 `unwired_export` entries and the remaining
  `clone_in_loop` / `empty_catch_swallow` / `silent_catch` batches
  (see `TECH-DEBT.md` Appendix C).
- `STATUS.md`/`PARITY.md` stale entries once the current wave lands.
