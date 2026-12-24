# Parity audit: instantWM (Rust) → instantWM-blood

Audit date: 2026-12-23, re-done at Blood HEAD `cfd004c` ("fix nested latency,
border round trips and launcher fallbacks") against Rust HEAD `dc307359`.
Rust tree: `/home/benjamin/stuff/instantWM` (`src/` 139,606 lines, inline tests
included). Blood tree: `/home/benjamin/stuff/instantWM-blood` (99 `.blood`
files, 45,193 lines including tests; C hosts: `x11_host.c` 1,939,
`dbus_host.c` 844, `wayland_host.c` ~12,100 and growing). Other agents were
editing the Blood tree during this audit, so Blood line counts are snapshots
and can drift by a few lines; the Rust tree is read-only and its counts are
exact. `blood check` passes (`ok: check`).

Method: every Rust module was walked and its public surface extracted; the
Blood tree was then searched for the corresponding symbols and behaviour and
both sides read where they disagreed. `STATUS.md` and the previous
`PARITY.md` (commit `79451a4`) were treated as claims to verify, not as
evidence; several of their findings turned out to be stale and are corrected
below.

## Summary

| Status | Module rows |
|---|---:|
| MISSING (no Blood implementation) | 6 |
| PARTIAL (something real is missing) | 34 |
| PORTED (all behaviour verified present) | 6 |

Plus the Blood-only modules listed at the end.

The port is still broad but shallow; the shallow end has moved a lot since
the last audit: the named-action catalog now matches Rust name for name
(111/111), most IPC mutations are implemented, pointer workflows (tiled
reorder drag, edge resize, slop drawing, tag drag, insertion preview) exist,
clipboard/primary selection, popups, idle inhibit, session lock and
screencopy are in the Wayland host, and `includes`/`[[tablet_buttons]]`/
unknown-key rejection are in the config decoder. The largest remaining holes
are XWayland (absent), the menu presentation path (models exist, nothing is
wired, and several actions spawn helpers that do not exist), monitor
configuration application, the XEmbed tray wiring, the Wayland animation /
touch / pointer-constraint surface, and reload side effects.

Notable environment facts at HEAD:

- **DRM/KMS hardware paths are TODO(hw).** `wayland_drm.blood` ports the seat,
  libinput, GBM/EGL, atomic-flip and VT policy, but this machine has no GPU,
  DRM node, seat or input device: every hardware path in the C host is marked
  TODO(hw) (`wayland_host.c:9447`, `wayland_drm.blood:40-50`) and only the pure
  functions are unit-tested.
- **XWayland is absent in Blood.** The Rust tree has a full implementation
  (`backend/wayland/compositor/xwayland.rs`, `session/xwayland.rs`, 2,049
  lines, recently extended for `_NET_WM_DESKTOP`/`_NET_ACTIVE_WINDOW` mirroring
  at Rust HEAD). In Blood, `xwayland` only appears as an IPC protocol name
  (`ipc/ipc.blood:320-321`, `ctl.blood:477`) and a comment
  (`wm/actions.blood:113`): X11 clients cannot run under the nested or DRM
  backends.

---

## Module parity table (worst first)

Status legend: **MISSING** = no implementation; **PARTIAL** = implementation
exists but a named behaviour is absent or a stub; **PORTED** = every behaviour
of the Rust module was found in Blood.

| Rust module (lines) | Blood file(s) (lines) | Status | Missing items / evidence |
|---|---|:--:|---|
| `backend/wayland/{compositor/xwayland.rs,session/xwayland.rs}` (2,049) | none | **MISSING** | No XWayland: zero occurrences of an XWayland server, socket or client path in the Blood tree (only the IPC protocol-name string, `ipc/ipc.blood:320-321`). X11 clients cannot run under the nested or DRM backends. |
| `backend/wayland/compositor/protocols/{ext_workspace,foreign_toplevel,output_management/,output_power}.rs` (2,941) | none | **MISSING** | None of `ext-workspace-v1`, `foreign-toplevel-list`, `wlr-output-management` or `output-power-management` appears in `wayland_host.c` (0 occurrences each). The host advertises only compositor/subcompositor/shm/seat/output/xdg-shell/layer-shell/data-device/primary-selection/idle-inhibit/idle-notify/session-lock/screencopy (`wayland_host.c:7465-7477`). |
| `backend/wayland/compositor/window/animations/` (3,892) | none | **MISSING** | No Wayland-side window animations (spawn, tag slide, offscreen transitions, layout preview). Only the generic geometry queue in `runtime/runtime.blood:1219-1294` exists; `animations.keyboard_placement_preview` is a config key with no animation behind it. |
| `backend/wayland/input/{touch.rs,pointer/constraints.rs,pointer/virtual_pointer.rs}` (1,119) | `wayland_host.c` touch object accepted but silent | **MISSING** | `wl_touch` has only a `release` request (`wayland_host.c:4046-4050`) - no touch events; no pointer constraints/lock/confine, no relative pointer, no virtual pointer/keyboard. |
| `backend/wayland/wallpaper.rs` (372) | `wm/desktop.blood:70` (unused) | **MISSING** | No Wayland wallpaper surface. `wallpaper_argv` has no caller and `runtime/runtime.blood:1137-1138` documents the gap; the IPC `Wallpaper` command spawns `feh`/`swaybg` as a process (`ipc/ipc_server.blood:1538-1552`) without any background integration. |
| `logging.rs` (59) | none | **MISSING** | No leveled logger and no `INSTANTWM_LOG` handling anywhere in the Blood tree. Only ad-hoc `Stdio.eprintln` calls. |
| `shortcuts/` (2,982) | `portal.blood` 476 | **PARTIAL** | Blood implements the *client* half of `org.freedesktop.portal.GlobalShortcuts` (documented in `portal.blood:1-21`); Rust implements the portal **backend** (`org.freedesktop.impl.portal.desktop.instantwm`), validating requests against WM keybinds, persisting them (`store.rs`) and showing a prompt UI. Missing: backend interface export, shortcut persistence, prompt UI. |
| `backend/x11/` (13,034) | `backend/x11.blood` 527, `x11_backend.blood` 1,280, `x11_host.c` 1,939 | **PARTIAL** | RandR configuration is read-only: the host only queries outputs (`wm_outputs`, `x11_host.c:1733`), never sets CRTCs/modes or mirrors, so `backend/monitor_policy.plan_outputs` still has no real caller. XEmbed tray helpers exist but `TrayRequest` is dropped (`runtime/runtime.blood:887-890`) and `tray_start` has no caller (`backend/systray.blood:388`). The EWMH atom surface is partial (name/pid/startup-id/window-type/dialog/desktop/state/{modal,max-vert,max-horz,fullscreen}/active-window/current-desktop/tray-opcode, `x11_backend.blood:114-134`, vs the full Rust atom set in `types/atoms.rs`). Also missing: X11 lid policy, `export_session_env` (`backend/x11/session.rs:33`), X11 wallpaper, startup/subscription parity, full focus/visibility policy, and a draw context beyond text/rect/image (`backend/x11.blood:357`). |
| `backend/wayland/` core: compositor, render, input, runtime, bar (44,097) | `backend/wayland.blood` 866, `wayland_backend.blood` 219, `wayland_host.c` ~12,100 | **PARTIAL** | Now present (new since the last audit): clipboard and primary-selection transfer with data offers (`wayland_host.c:5129-5460`), popup grab and dismissal plus positioner math (`:2768-2770`, `:3471`, `wayland.blood:391-473`), layer-shell exclusive-zone reserves (`:2443`, `:8028`), idle inhibit/notify, `ext_session_lock_v1` end to end (`:6100-6170`), `zwlr_screencopy` plus the WM capture path (`:6133-6205`, `wmwl_capture_rgba`). Remaining: client cursor surfaces (explicit TODO, `:4017-4022`), surface transforms, drag-and-drop icon compositing, layer-shell keyboard interactivity (`:4961` TODO), presentation-time, xdg-activation, fractional scale/viewporter, server-side decorations, tablet protocol, keyboard recovery, async bar rendering, output mirroring, output-management, ext-workspace/foreign-toplevel, XWayland, wallpaper, animations, touch, pointer constraints/relative/virtual devices. |
| `ipc/` (4,107) + `bin/` (1,561) | `ipc/ipc.blood` 837, `ipc/ipc_server.blood` 1,896, `ipc/ctl.blood` 900, `ctl/` 35 | **PARTIAL** | Types are complete, but the wire format is JSON instead of Rust bincode (`ipc/ipc.blood:8-16`; Rust `ipc/mod.rs:260-274`), so Rust `instantwmctl` and the Blood WM cannot talk to each other. Mutations are now largely implemented (`route_command_with`, `ipc_server.blood:1313` onward): Monitor Switch/Next/Prev/Set, Window List/Info/Focus/Resize/Close, Scratchpad Status/Show/Hide/Toggle/Resize/Create/Restore, Keyboard List/Status/Next/Prev/Set/Add/Remove/SwapEscape, Input List/Devices/PointerAccel/AccelProfile/ScrollFactor, Config Get/Set/Toggle/SetMany, PersistConfig/Keyboard/Input, Wallpaper, Test, SetTheme. Still unsupported: `PendingTmpRule` (falls through to `handle_query`, which answers `unsupported`, `ipc/ipc.blood:418`), `Config Unset` at runtime (`ipc_server.blood:1452`) and `PersistConfig Unset` (`:393`); `Input Tap/NaturalScroll/LeftHanded` only store into config (`:1477-1490`, no backend apply); `Monitor Set` records the patch without applying it to outputs (`:676-679`). |
| `config/` (5,653) | `config/config.blood` 590, `config_toml.blood` 1,196, `config_decode.blood` 416, `config_runtime.blood` 248 | **PARTIAL** | Now present: `includes` merging (`config_toml.blood:972-992`), `[[tablet_buttons]]` (`:547`), the legacy top-level `raise_floating_on_click` (`:169-174`), unknown-key rejection (`reject_unknown_keys`, `:64`). Gaps: the include-aware loader is not wired - `parse_config_with_includes` is only called from tests, while `main.blood:102`, `desktop.blood:383` and the IPC reload use plain `parse_config`, so `includes` files are ignored at runtime. Runtime get/set keys still omit `colors.*`, `keyboard.*`, `input.*` and `monitors.*` (`config_runtime.blood:217-232`). The keysym table remains a finite hand-written list (`config_decode.blood:12-77`) instead of XKB name resolution, though a parity test compares it against the installed headers. |
| `actions/` (2,252) | `wm/actions.blood` 1,211 | **PARTIAL** | Catalog now matches exactly: 111 names on both sides (diff of `named.rs` `name:` entries against `action_catalog()`, including `view_tag`, `actions.blood:1096`), and every catalog name has a dispatch arm. But an arm is not parity: overview policy differs on 22 actions (see the named-actions section); `draw_window` still just re-emits current geometry (`actions.blood:754-765`) except on the keybind path, which is intercepted to start the slop gesture (`runtime.blood:731-745`); `window_menu`, `window_menu_reverse`, `window_properties` and `layout_menu` spawn helper binaries that exist in neither repo (`actions.blood:920-922`, `:538`); `toggle_bottom_bar` ignores its argument (`:341-354`); `set_mode placement` is a reserved no-op (`:200-203`); `inc_gaps`/`inc_master_count` silently use 0 when the numeric arg fails to parse (`:629-632`). |
| `mouse/` (7,822) | `runtime/mouse_runtime.blood` 1,682 + X11 drag path in `x11_backend.blood` | **PARTIAL** | Now present: tiled reorder drag with live insertion-target preview (`mouse_runtime.blood:805-920`), border-band tree resize scoped to the grabbed side (`:921-1120`), the slop drawing gesture with overlay rasterizer (`:1253-1682`), tag drag with Shift/Ctrl/Alt bulk semantics (`:410-494`), hover focus (`runtime.blood:802-817`), monitor-at-pointer selection (`runtime.blood:755-765`), floating-edge cursors. Missing: title-bar drag (the backend has no title area, `runtime.blood:626-628`), bottom-bar drag gestures, hot corners, hover offers/outline (nine-shape directional floating-edge cursors are present on both backends), sidebar gestures, warp-target policy, aspect resize, tablet buttons, and full binding coverage: 7 grabbed mouse chords (`mouse_runtime.blood:379-390`) vs Rust's 58 compiled button entries (`config/buttons.rs`). |
| `layouts/` (10,890) | `layout/layout.blood` 740, `layout_manager.blood` 351, `arrange.blood` 431, `insertion_targets.blood` 1,546 | **PARTIAL** | Tree core, presets, constrain/span solver, insertion scoring, reconcile, resize/swap/promote, per-tag memory, gaps, the full insertion-target planner (`insertion_targets.blood:1133-1546`) and placement actions (`placement_select/apply/cancel/swap_or_resize/cycle/center`, `wm/actions.blood:455-1000`) are present. Missing: `resize_commands`/`resize_ops` parity, `constraints.rs` as a module (logic is embedded in `insertion_targets`), and some tree-preset activation commands. |
| `monitor.rs` (1,240) + `backend/output{,/allocation,/intent,/lid}.rs` (1,306) | `backend/monitor_policy.blood` 464 + model/actions | **PARTIAL** | Monitor/selector handling exists (`resolve_monitor_selector` in `ipc_server`, `manage.blood:131` and `rules.blood`; selection in `actions.blood:606+`), and output allocation/compaction planning exists in `monitor_policy` and `wayland_drm`. Missing as a management layer: `apply_monitor_config`, `refresh_monitor_layout`, `resync_monitor_ui_metrics`, `transfer_client`, `monitor_at_pointer`, `id_in_direction`, `focus_monitor` (none of these names exist outside tests), plus X11 lid policy and hotplug policy application. |
| `output_mirror.rs` (1,016) | `backend/monitor_policy.blood` 464 | **PARTIAL** | Mirror declaration parsing and the fit ladder are ported (`monitor_policy.blood:117-430`), but `plan_outputs` (`:233`) still has no production caller - the IPC Monitor Set handler explicitly records the config without applying it (`ipc_server.blood:676-679`). No CRTC mirroring in `x11_host.c`, no output-management apply on Wayland. |
| `systray/` (5,304) | `backend/systray.blood` 563, `sni.blood` 654, `dbus.blood` 654, `dbus_runtime.blood` 762, `systray/icon_theme.blood` 545 | **PARTIAL** | SNI discovery/menu model and the DBusMenu tray menu are wired into the runtime (`runtime.blood:47-52`, `:367-430`, `tray_items` at `:40`). Missing: XEmbed tray is not wired (`TrayRequest` no-op, `runtime.blood:887-890`; `tray_start` uncalled, `systray.blood:388`); the themed icon lookup is implemented but dead - every public function of `systray/icon_theme.blood` is unreferenced outside that file; no full icon-theme search path in the bar; no instantmenu tray embedding. |
| `client/` (5,002) | `wm/manage.blood` 295, `wm/rules.blood` 242, `wm/floating.blood` 519 | **PARTIAL** | Initial rules and `rule.monitor` are now applied (`wm/manage.blood:131`, matching Rust `client/rules.rs:557-575`). Missing: `update_transient_for`/transient stacking, re-applying rules on property changes (there is no PropertyNotify handler in `x11_backend.blood`), the `show_window`/`hide_for_user` split, `scale_client`, and close preview. Pending launch/startup-id matching is only a model (`wm/rules.blood:186-197`). |
| `bar.rs` (485) + `bar/` (5,607) | `ui/bar.blood` 1,784, `bar_runtime.blood` 672, `status_source.blood` 391, `paint.blood` 104 | **PARTIAL** | Tag cells (baseline + next-empty policy), title/status/tray hit slots, i3bar parsing, click events, status source/clock fallback, paint list, hover and the layout-menu entry model (`ui/bar.blood:1727-1780`) are present. Missing: the `BarChange` invalidation/coalescing model (no `BarChange` in Blood), bar image support, and presentation of the menus (the models are not wired into the runtime). |
| `menu.rs` (696) + `menu_presenter.rs` (285) | `ui/menu_ui.blood` 335 | **PARTIAL** | The menu model and presentation helpers (layout, key routing, paint list) exist, but nothing in the runtime calls `menu_ui` for the window switcher/layout chooser/property editor, and the instantmenu child-process host (`menu_presenter.rs:257` spawns `sh`) is not ported. |
| `window_menu.rs` (287) | `wm/menus.blood` 306 (shared) | **PARTIAL** | The switcher model exists (`menus.blood:155-259`) but has no caller; the `window_menu` action spawns `instantwm-window-menu`, a binary that exists in neither repo (`wm/actions.blood:920-921`). |
| `window_properties.rs` (642) | `wm/menus.blood:282` (model only) | **PARTIAL** | Only a property-editor menu model exists; no editor UI or interaction, and the action spawns `instantwm-window-properties`, which does not exist (`wm/actions.blood:922`). |
| `floating/` (2,144) | `wm/floating.blood` 519 | **PARTIAL** | Placement toggles, center, snap advance, fullscreen/fake-fullscreen, maximize requests, scratchpad promote/show/hide/toggle/restore and edge geometry are present; named scratchpad show/hide/all/resize now exist inline in the IPC layer (`ipc_server.blood:888+`). Missing in the model: `finish_scratchpad_hides`, `collect_scratchpad_info`, `reset_snap`/`change_snap` as separate operations (`snap_advance` covers advancing), and `set_window_mode` (presentation modes). |
| `overview.rs` (823) | `wm/overview.blood` 398 | **PARTIAL** | Card order, weighted grid, neighbour navigation, hover-at-point, confirm/toggle, z-order and eligibility are present. Missing: card gestures (`begin_card_gesture`/`update_card_gesture`/`finish_card_gesture`, Rust `overview.rs:182-213`, `:467`) and `follow_focus` reconciliation. |
| `tags/` (1,992) | `wm/tags.blood` 228 | **PARTIAL** | View ops, client tagging, shift, sticky, distribute and naming are present (bar tag-cell policy is in `ui/bar.blood:195-267`). `send_to_monitor` is simplified (`wm/actions.blood:606-626`): it moves the client and optionally selects the monitor, whereas Rust (`tags/send_mon_impl.rs:74-87`) chooses `FloatingProportional` vs `DirectTransfer` and preserves focus. |
| `focus.rs` (1,641) | `wm/focus.blood` 364 + runtime | **PARTIAL** | Resolution, modal redirect, commit, stack cycling, directional focus with edge policies, wrap handling (`focus.blood:229-310`), activation, hover focus (`runtime.blood:802-817`), raise-on-click (`runtime.blood:685-687`) and monitor-at-pointer (`runtime.blood:755-765`) are present. Missing: modality updates, focus transition/refresh machinery, and `select_monitor_for_client` as a separate helper. |
| `core_state.rs` (1,159) + `core_state/` (2,489) | `core/core_state.blood` 166 | **PARTIAL** | Mode enum, placement session, pending hides, status override, overview-saved view and keyboard layout index are present. Missing: hot corners, hover/interaction state, gesture state, interaction outline, keyboard MRU, `DerivedState`/layout-work targets, `BindingConfig`, `handle_mode_transition`, and the whole interactions/ subtree. |
| `keyboard.rs` (559) | `core/keyboard.blood` 160 | **PARTIAL** | Binding scopes, placement chord rules, numlock cleaning and passive bindings are present. Missing: the Alt-Tab MRU helper (`alt_tab_key`; no `alt_tab`/MRU code in Blood) and several binding-table details in `handle_keysym`. |
| `keyboard_layout.rs` (196) | `core/keyboard_layout.blood` 183 | **PARTIAL** | The layout list model matches. On X11 the setxkbmap path matches Rust (`backend/x11/keyboard.rs:14-28` also shells out), but Blood spawns setxkbmap on every backend (`wm/actions.blood:577-580`), so the Wayland backends never get their keymap changed (Rust uses `ctx.apply_keyboard_layout` → `set_keyboard_layout`, `contexts.rs:237-240`). |
| `reload.rs` (200) | `wm/desktop.blood:366-397` + `ipc/ipc_server.blood:1315-1326` | **PARTIAL** | Blood reloads the config, re-normalizes the mode and re-runs `exec`. Missing: keyboard-layout re-init, status-source restart when `status_command` changes, monitor/input/cursor config apply queues, UI-metric resync, bar appearance invalidation, EWMH desktop property update, key-grab refresh and focus refresh (Rust `reload.rs:25-62`). |
| `hooks.rs` (326) | `wm/desktop.blood:199-234` | **PARTIAL** | Snapshot/diff/dispatch are present and the env pairs are computed (`INSTANTWM_HOOK_EVENT`/`INSTANTWM_MONITORS`/`INSTANTWM_MONITOR`, `desktop.blood:213-214`), but they are dropped at spawn: the `Spawn` effect carries only `argv` (`runtime/backend.blood`), `spawn_argv` has no env parameter (`runtime/runtime.blood:140-150`) and `runtime.blood:1041-1044` documents the gap. Rust sets them on the child (`hooks.rs:135`). |
| `runtime.rs` (556) | `runtime/runtime.blood` 1,397 | **PARTIAL** | Blood's runtime is the whole event loop, so the shared Rust tick helpers are not 1:1: pending-work ordering, monitor/input/cursor apply queues, layout-work targets and animation frame interval policy are not all represented. Key grabs are re-installed only on `MappingNotify` (`runtime.blood:279-283`), not after reload. |
| `startup/` (294) | `core/startup.blood` 147 + `wm/desktop.blood` | **PARTIAL** | CLI flags, backend auto-detection, config path, autostart and exec/exec_once are present. `--print-config` prints a short hand-written template (`startup.blood:65-146`) instead of Rust's serialized default `UserConfig` (`startup/mod.rs:83-88`), so it omits keybinds, rules, hooks, modes, monitors and tablet sections. |
| `toggles.rs` (337) | `wm/actions.blood`, `wm/tags.blood` | **PARTIAL** | toggle_bar, toggle_sticky, toggle_locked, unhide_all and bottom-bar visibility exist. `toggle_bottom_bar [toggle\|on\|off]` ignores its argument and always toggles (`wm/actions.blood:341-354`); Rust parses `ToggleAction`. |
| `contexts.rs` (997) + `backend/mod.rs` (202) | `runtime/backend.blood` 165 | **PARTIAL** | The Backend effect service has 18 operations (`backend.blood:58-75`) vs `WmCtx`'s 55 public functions. Not in the seam: `apply_keyboard_layout`, `apply_monitor_configs`, `reconcile_bars`, `refresh_key_grabs`, `set_wallpaper`, `update_ewmh_desktop_props`, `get_input_devices`, `list_display_modes`, cursor warping to clients, window animations, modal keyboard, `sync_client_list`, tag property sync. |
| `types/` (7,444) | `core/types.blood` 545 (+ types spread over `model.blood`, `config.blood`, `ipc.blood`) | **PARTIAL** | Blood keeps geometry/tag/mod-constants/keysym/color/hint types. Missing relative to Rust: the `Modifier` enum and `ModifierNameError` (`types/modifier.rs:37-204`; Blood has u16 bit constants, `core/types.blood:247+`), `KeysymNameError`, the complete keysym constant table, monitor z-order/tag-state helpers, client iterators, and button/command types. |
| `geometry.rs` (461) | `core/types.blood` + `layout/arrange.blood` | **PARTIAL** | Basic rect algebra and gaps are present. Missing by exact name: `constrain_size`, `enforce_minimum`, `with_size_hints`, `clamp_position`, `contains_resize_border_point`, `manhattan_distance`, `intersects_other` (some equivalents live in `insertion_targets` constrained-bounds code and `mouse_runtime.manhattan`). |
| `animation.rs` (356) | `runtime/runtime.blood:1219-1294` | **PARTIAL** | Geometry interpolation, easing, duration policy and distance threshold are ported. Missing: spawn animation, tag-slide animation (`scroll_view_with_slide`), `LayoutPreviewAnimation` (keyboard placement preview) and the fixed-distance start-rect policy. |
| `util.rs` (199) | `runtime/runtime.blood:139-180` | **PARTIAL** | `spawn` and detached children exist with stderr reporting. Missing: process-group signalling, async child reaping, executable checks, and launch-environment preparation (startup id / DISPLAY / WAYLAND_DISPLAY). |
| `fuzzing/` (343) + `fuzz/fuzz_targets/wayland_actions.rs` + `bin/instantwm-fuzz.rs` | `fuzz/*_tests.blood` 1,110 | **PARTIAL** | Blood now has 4 fuzz/stress suites (16 tests): config/keysym decoding, IPC JSON codec, layout invariants, TOML and backend wire-event decoders (`instantwm/fuzz/`). The Rust side is a replayable hostile-Wayland-client harness (`src/fuzzing/mod.rs`, 512-action limit, 3 clients) plus the `instantwm-fuzz` replay binary; that harness and the seed corpus are not ported. |
| `model.rs` (903) | `core/model.blood` 904 | **PORTED** | All model behaviour is present; the API is index/lookup-based instead of Rust's reference-based accessors. |
| `ipc_types.rs` (727) | `ipc/ipc.blood:140-640` | **PORTED** | All 25 `IpcCommand` variants, every sub-command variant and all 21 `Response` variants exist (verified by enum diff); type simplifications and the JSON wire format are documented (`ipc.blood:8-45`). |
| `constants/` (26) | `runtime/runtime.blood` | **PORTED** | Animation constants (`DEFAULT_ANIMATION_MS`, distance threshold, frame interval) are present. |
| `wm.rs` (65) | `core/model.blood` + `core/core_state.blood` | **PORTED** | The `Wm<B>` wrapper role is filled by `CoreState` + the `Backend` effect service; backend kind is a string. |
| `lib.rs` (57) + `main.rs` | `main.blood` 231 | **PORTED** | Module wiring is replaced by the package layout; the entry point parses the CLI, prints help/version/actions/config, auto-detects the backend and runs the shared session. |
| `test_support.rs` (228) | `runtime/backend.blood` FakeBackend + per-test helpers | **PORTED** | Equivalent test scaffolding: a `FakeBackend` implementing the effect service, plus host selftests for X11/Wayland. |

---

## Cross-cutting surfaces

### Named actions (`actions/named.rs` vs `action_catalog()` + dispatcher)

- Catalog: **111 Blood / 111 Rust**, identical name sets (diff of `named.rs` `name:` literals against `ad("...")` entries). `view_tag` is now present (`wm/actions.blood:1096`, dispatcher `:782`).
- Dispatcher: every catalog name has a match arm. But an arm is not parity:
  - `draw_window` (`wm/actions.blood:754-765`) only emits a Configure with the window's current geometry, except on the keybind path where `runtime.blood:731-745` intercepts it and starts the slop gesture (the bar resize widget also starts slop, `mouse_runtime.blood:566-570`). Invoked via IPC `run-action`, it is a no-op.
  - `window_menu`, `window_menu_reverse`, `window_properties` (`:920-922`) and `layout_menu` (`:538`) spawn `instantwm-window-menu`, `instantwm-layout-menu` and `instantwm-window-properties` - none of these binaries exist in either repository. The in-process menu models in `wm/menus.blood` and `ui/menu_ui.blood` are never called.
  - `toggle_bottom_bar` ignores `[toggle|on|off]` (`:341-354`).
  - `set_mode placement` is a reserved no-op (`:200-203`); Rust validates and switches to any configured named mode.
  - `inc_gaps`/`inc_master_count` silently use 0 when the numeric arg fails to parse (`:629-632`); Rust returns an error.
- Overview transitions: Rust has explicit entries (default Confirm); Blood encodes 9 Cancel and 49 Preserve groups (`wm/actions.blood:17-38`). Comparing all 111 actions finds **22 divergences**: `draw_window`, `window_menu`, `window_menu_reverse`, `window_properties` (Rust Confirm, Blood Preserve); `focus_last` (Rust Cancel, Blood Preserve); `focus_stack` (Rust Preserve, Blood Cancel); `prev_keyboard_layout` (Rust Preserve, Blood Confirm); and all 13 `placement_*` navigation/swap/resize actions plus `placement_center` (Rust Confirm, Blood Preserve).

### IPC commands (`ipc_types.rs` vs `ipc.blood` / `ipc_server.blood`)

Type layer: complete (25 commands, 21 responses). Server behaviour at HEAD (`route_command_with`, `ipc_server.blood:1313`):

| Command | Blood | Notes |
|---|---|---|
| Status, Reload, RunAction, UpdateStatus | handled | `Reload` re-runs `exec` after a successful reload |
| Tag (List/Name/Reset), LayoutList, LayoutStatus, ListModes, ListKeybinds | handled | |
| GetTheme, ListThemes, SetTheme | handled | `SetTheme` updates theme + colors (`:1560-1575`) |
| Monitor | Switch/Next/Prev/Set handled; List/Modes via query | `Set` merges and validates but does not apply outputs (`:676-679`); `Modes` is read-only |
| Window | List/Info/Focus/Resize/Close handled | |
| Scratchpad | Status/Show/Hide/Toggle/Resize/Create/Restore handled | |
| Keyboard | List/Status/Next/Prev/Set/Add/Remove/SwapEscape handled | |
| Input | List/Devices/PointerAccel/AccelProfile/ScrollFactor handled; Tap/NaturalScroll/LeftHanded only stored into config | no backend input-config apply op |
| Config | Get/Set/Toggle/SetMany handled; Unset unsupported at runtime | `ipc_server.blood:1452`; persisted edit `Unset` also unsupported (`:393`) |
| PersistConfig/PersistMonitor/PersistKeyboard/PersistInput | handled (TOML patching) | monitor config is written, not applied |
| Wallpaper | handled | spawns `feh --bg-fill` (X11) or `swaybg` (`:1538-1552`) |
| Test | handled | gated on `INSTANTWM_TEST=1` (`:1553-1560`) |
| PendingTmpRule | **unsupported** | Falls through to `handle_query`, which answers `unsupported` (`ipc/ipc.blood:418`), although the model exists (`wm/rules.blood:254-320`) |

The wire format is still JSON rather than bincode (`ipc.blood:8-16` vs `ipc/mod.rs:260-274`); the Blood `ctl` client is the only client that works with the Blood WM.

### Configuration (`config_toml.rs` vs `config_toml.blood` / `config.blood`)

Sections parsed in both: `theme`, `[colors]`, `[fonts]`, `[window]`, `[bar]`, `[layout]`, `[tags]`, `[focus]`, `[animations]`, `[cursor]`, `[systray]`, `[keyboard]`, `[input.<id>]`, `[monitors.<name>]`, `[[rules]]`, `[[hooks]]`, `[[keybinds]]`, `[[desktop_keybinds]]`, `[modes.<name>]`, `exec`, `exec_once`, `status_command`, `disable_default_desktop_keybinds`, plus `[[tablet_buttons]]`.

Now matching Rust: `includes` (parser only - see the module table: not wired into the loader), the legacy top-level `raise_floating_on_click`, and rejection of unknown keys. Remaining gaps: runtime get/set does not expose `colors.*`, `keyboard.*`, `input.*` or `monitors.*` (`config_runtime.blood:217-232`); the keysym name table is finite rather than XKB-resolved (`config_decode.blood:12-77`).

### Default keybinds (`config/keybindings.rs` vs `config_decode.blood`)

- Global: Rust 123 literal `key!` entries + 54 generated tag chords = 177; Blood 129 `keys.push` statements (6 of them inside the 9× tag loop) = 123 + 54 = 177. A name-level diff of bound named actions finds no action bound on only one side; a full chord-by-chord keysym diff was not attempted.
- Desktop: 29 = 29. Placement: 29 = 29.
- The previous audit's mic-mute "divergence" was a false positive: Rust's `media::MIC_MUTE` is literally `["ins","assist","run","vm"]` (`config/commands_common.rs:19`), the same command Blood binds to `XF86AudioMicMute` (`config_decode.blood:276`).

### Default rules

14 compiled rules on both sides with the same classes and float behaviours (Rust `config/rules.rs:22-50`; Blood `wm/rules.blood:136`). Rule matching fields all exist; `rule.monitor` is now applied on manage (`wm/manage.blood:131`).

### Themes

7 themes on both sides: classic, catppuccin latte/frappe/macchiato/mocha, nord, gruvbox (Rust `config_toml.rs` ColorTheme; Blood `config.blood:9-11`). The `[colors]` override schema is fully parsed in Blood (`config_toml.blood:1155` `apply_colors`).

### System tray protocols

- StatusNotifierItem (D-Bus): watcher registration, item discovery, icon pixmaps, DBusMenu row model **and** the tray-menu presentation in the runtime (`runtime.blood:367-430`) exist. Missing: themed icon lookup at runtime - the `icon_theme` module exists but is unused, so the icon-theme search path never runs.
- XEmbed (X11): protocol helpers, manager window, docking and layout exist (`backend/systray.blood`), but nothing is wired - the runtime drops dock requests (`runtime.blood:887-890`) and no code calls `tray_start`/`tray_dock_icon`.

### Man page and README

- Man page: Rust `instantwm.1` is 313 lines (OPTIONS, USAGE, CUSTOMIZATION, KEYBIND CONFIGURATION, SEE ALSO/ISSUES/BUGS). Blood `instantwm/instantwm.1` is 69 lines (OPTIONS, CONFIGURATION, KEYBINDINGS, IPC, ENVIRONMENT, FILES): no keyboard/mouse command reference, no modifier/keys tables.
- README features: the Blood README is a port description whose layout block is stale (`actions.blood # 110 named actions`; it is 111) and it does not carry the Rust feature list. Checking the Rust list against the code: hybrid tiling/floating ✔, keyboard ✔, mouse workflows partial, start menu ✔, desktop bindings ✔, multi-monitor selection ✔ / configuration ✘, tag system ✔, overview partial, edge scratchpads ✔, drag by title ✘, drag onto tags ✔, Rio-like drawing ✔ (slop now), animations ✘ (geometry only), hover indicators bar-only, status markup ✔ (parsed; not rendered on either side), color indicators ✔.

---

## Blood-only modules (reverse direction)

| Blood module | Lines | Note |
|---|---:|---|
| `backend/x11.blood` + `x11_host.c` | 527 + 1,939 C | Flat extern X11 host (70 `wm_*` ops: connection, properties, grabs, Xft text/rect/image, bar/tray/overlay windows). FFI substrate for `backend/x11/`. |
| `backend/wayland.blood` + `wayland_host.c` | 866 + ~12,100 C | Nested compositor host (74 `wmwl_*` ops): globals, EGL/GLES2 composition, session lock, screencopy, clipboard, plus the DRM entry points at the bottom. Replaces Smithay. |
| `dbus.blood` + `dbus_host.c` | 654 + 844 C | Flat libdbus host and message/iterator model; Rust uses zbus directly inside systray/portal. |
| `dbus_runtime.blood` | 762 | Live tray + portal connections and a bounded per-tick pump. |
| `sni.blood` | 654 | StatusNotifierItem model, pixmap decode, menu rows. Maps to `systray/status_notifier/*`. |
| `portal.blood` | 476 | GlobalShortcuts **client** state machine; Rust `shortcuts/` is the portal **backend**. Role divergence, not a straight port. |
| `wayland_drm.blood` | 1,082 | DRM/KMS session policy + backend layer (libseat/udev/libinput/GBM/atomic/VT, lid policy, input mapping). Hardware TODO(hw). |
| `backend/monitor_policy.blood` | 464 | Pure output/mirror planning from `output_mirror.rs`, `monitor.rs` and `backend/x11/randr/policy.rs`. Dead code outside tests. |
| `runtime/backend.blood` | 165 | The `Backend` effect service + `FakeBackend` + TextMetrics. Replaces the `WmCtx` dispatch seam. |
| `config/config_decode.blood` | 416 | Keybind decoding, default key tables, keysym table, binding merge. Maps to `config/keybind_config.rs` + `config/keybindings.rs`. |
| `ui/paint.blood` | 104 | Backend-neutral paint display list shared by bar scene and renderers. |
| `ui/status_source.blood` | 391 | Status command child, i3bar stream ingestion, click events, clock fallback. |
| `ipc/ctl.blood` + `ctl/` package | 900 + 35 | `instantwmctl` client parser/formatter and a separate `ctl` package entry. Replaces `src/bin/{instantwmctl.rs,ctl/}`. |
| `wm/desktop.blood` | 397 | Desktop integration: exec/autostart, monitor hooks, persisted TOML edits, reload. Splits `startup/`, `hooks.rs`, `reload.rs`, `config/persist.rs`. |
| `ui/menu_ui.blood` | 335 | Built-in menu presentation (layout, key routing, paint) as an override-redirect fallback; Rust delegates to the external instantMENU process (`menu_presenter.rs`). |
| `fuzz/*_tests.blood` | 1,110 | Property/fuzz suites for config decoding, IPC JSON, layout invariants and TOML/wire decoders; Rust uses cargo-fuzz + a hostile-client replay harness. |

---

## Next 10 things to port (ranked by user-visible importance)

1. **XWayland** (`backend/wayland/{compositor,session}/xwayland.rs`): without it no X11 application runs under the nested or DRM backends. Rust HEAD just improved `_NET_WM_DESKTOP`/`_NET_ACTIVE_WINDOW` handling for it.
2. **Menus and the helper-binary spawns**: wire `wm/menus.blood` + `ui/menu_ui.blood` to the runtime for the window switcher, layout chooser and property editor, and stop spawning `instantwm-window-menu`/`instantwm-layout-menu`/`instantwm-window-properties`, which exist nowhere (`wm/actions.blood:538,920-922`).
3. **Monitor configuration application**: give `plan_outputs` a caller, set RandR CRTCs on X11, apply output-management on Wayland, add hotplug/lid policy and spawn the wallpaper (`monitor_policy.blood:233`, `ipc_server.blood:676-679`, `x11_host.c:1733`).
4. **Systray completion**: handle `TrayRequest` and call the XEmbed helpers, use `systray/icon_theme.blood` for themed icons, and render SNI icons through the bar scene (`runtime.blood:887-890`, `systray.blood:388`).
5. **Wayland feature surface**: window animations, touch events, pointer constraints/relative pointer/virtual devices, presentation-time, xdg-activation, fractional scale, output-management, ext-workspace/foreign-toplevel (`wayland_host.c:4017-4022`, `:4046-4050`, `:7465-7477`).
6. **Reload side effects and apply queues**: keyboard layout init, status restart, monitor/input/cursor applies, bar invalidation, EWMH desktop props, key-grab refresh, focus refresh (`reload.rs:25-62` vs `ipc_server.blood:1315-1326`).
7. **Config fidelity**: wire `parse_config_with_includes` into the loader, expose `colors.*`/`keyboard.*`/`input.*`/`monitors.*` at runtime, and finish the keysym table (`main.blood:102`, `config_runtime.blood:217-232`).
8. **GlobalShortcuts portal backend** (`shortcuts/portal.rs`, `store.rs`, prompt UI): Blood currently only models the client side (`portal.blood:1-21`).
9. **Pointer-workflow completion**: title drag, bottom-bar gestures, hot corners, warp policy, aspect resize, tablet buttons, and the remaining button bindings (7 grabbed chords vs 58 compiled buttons, `mouse_runtime.blood:379-390`).
10. **Overview gestures + animations**: card drag gestures, `follow_focus`, and spawn/tag-slide/layout-preview animations (`overview.rs:182-213,467`, `animation.rs`).

Honourable mentions: IPC `PendingTmpRule` and `Config Unset`; `logging.rs`; hook environment variables at spawn; `--print-config` full template; session environment export; the hostile-client fuzz harness.
