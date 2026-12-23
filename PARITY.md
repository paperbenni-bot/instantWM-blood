# Parity audit: instantWM (Rust) → instantWM-blood

Audit date: 2026-12-23. Rust tree: `/home/benjamin/stuff/instantWM` at `src/`
(139,606 lines, inline tests included, plus `tests/` 1,462). Blood tree:
`/home/benjamin/stuff/instantWM-blood` (95 `.blood` files, ~40,000 lines including
~12,700 test lines; hand-written C hosts: `x11_host.c` 1,919, `dbus_host.c` 844,
`wayland_host.c` ~8,900 and growing). The Blood tree was being edited by other
agents during this audit, so Blood line counts are snapshots and can drift;
protocol tables that appeared mid-audit are called out where relevant.

Method: every Rust module was walked, its public surface extracted, and the
Blood tree searched for the corresponding symbols and behaviour. Where the two
sides disagreed, both files were read. `STATUS.md` was treated as a claim to
verify, not evidence. Line counts for the Blood tree may drift by a few lines
because other agents are editing it concurrently; the Rust tree is read-only.
The Blood port is ~1/4 of the Rust source by line count, so most rows below are
PARTIAL by construction; the interesting part is *what* is missing.

## Summary

| Status | Module rows |
|---|---:|
| MISSING (no Blood implementation) | 8 |
| PARTIAL (something real is missing) | 33 |
| PORTED (all behaviour verified present) | 6 |

Plus 14 Blood-only modules (listed at the end), most of which are host
shims, architecture substitutions, or features the Rust tree has no
separate module for.

The port is broad but shallow: nearly every Rust area has a Blood
counterpart, yet only `model.rs`, `ipc_types.rs` (the type layer),
`constants/`, `wm.rs`, `lib.rs/main.rs` and `test_support.rs` clear the
"all behaviour present" bar. The largest behavioural holes are the Wayland
protocol surface, the X11 RandR/systray wiring, pointer/mouse workflows, the
IPC mutation commands, and menus that spawn helper binaries which do not exist.

---

## Module parity table (worst first)

Status legend: **MISSING** = no implementation; **PARTIAL** = implementation
exists but a named behaviour is absent or a stub; **PORTED** = every behaviour
of the Rust module was found in Blood.

| Rust module (lines) | Blood file(s) (lines) | Status | Missing items / evidence |
|---|---|:--:|---|
| `backend/wayland/compositor/protocols/{ext_workspace,foreign_toplevel,output_management/,output_power}.rs` (2,945) | none | **MISSING** | No `ext-workspace-v1`, `foreign-toplevel-list`, `wlr-output-management`, or output-power globals are advertised (0 occurrences of each name in `wayland_host.c`). The host creates only compositor/subcompositor/shm/seat/output/xdg-shell/layer-shell/data-device globals (`wayland_host.c:7175-7182`). |
| `backend/wayland/compositor/session_lock.rs` (614) | `wayland_host.c` (interface table only) | **MISSING** | `ext-session-lock-v1` is not advertised: during the audit the generated interface tables appeared in `wayland_host.c:1301-1356`, but there is no global, bind handler or lock-surface implementation yet. A nested/DRM Blood session cannot be locked by a lockscreen. |
| `backend/wayland/{compositor/xwayland.rs, session/xwayland.rs}` (2,049) | none | **MISSING** | No XWayland. X11 clients cannot run under the nested or DRM backends. |
| `backend/wayland/wallpaper.rs` (372) | none | **MISSING** | No Wayland wallpaper process. `wm/desktop.blood:70` has `wallpaper_argv` but nothing calls it; `runtime/runtime.blood:1041-1042` documents the gap. |
| `backend/wayland/compositor/window/animations/` (3,892) | none | **MISSING** | No Wayland-side window animations/transitions (spawn, tag slide, offscreen). Only the generic geometry queue in `runtime.blood:1119-1294` exists. |
| `backend/wayland/input/{touch.rs, pointer/constraints.rs, pointer/virtual_pointer.rs}` (part of 6,819) | `wayland_host.c` touch object accepted but silent (`seat_get_touch`) | **MISSING** | No touch capability/events, no pointer constraints/lock/confine, no relative pointer, no virtual pointer/keyboard. |
| `fuzzing/` (282) + `bin/instantwm-fuzz.rs` (61) + `fuzz/` | none | **MISSING** | No fuzz targets or harness anywhere in the Blood tree. |
| `logging.rs` (59) | none | **MISSING** | No leveled logger; `INSTANTWM_LOG=info|debug|trace` is not honoured. Only ad-hoc `Stdio.eprintln` calls. |
| `backend/wayland/` core: compositor, render, input, runtime, bar (44,097) | `backend/wayland.blood` 419, `wayland_backend.blood` 210, `wayland_host.c` ~8,900 | **PARTIAL** | Documented in `wayland_host.c:59-68`: no clipboard/data-offer transfer, popup constraint math or grabs/dismissal, layer-shell exclusive zones, client cursor surfaces, surface transforms, screenshots. Also idle-inhibit (interface table appeared mid-audit, not advertised), presentation-time, xdg-activation, fractional scale, server-side decorations, tablet pads, keyboard recovery, mirror/insertion-overlay/scene rendering, async bar render, DRM topology/VRR/output-config, screencopy and image capture (only a test capture exists), and Wayland wallpaper. Nested compositor covers core protocols + EGL/GLES2 only. |
| `backend/x11/` (13,034) | `backend/x11.blood` 514, `x11_backend.blood` 1,109, `x11_host.c` 1,919 | **PARTIAL** | RandR configuration (crtc/mode/mirror/lid policy) is read-only: the host only queries outputs (`x11_host.c:1697-1735`), never sets CRTCs; `backend/monitor_policy.plan_outputs` has no caller. XEmbed tray helpers exist but `TrayRequest` is dropped (`runtime/runtime.blood:791-793`) and `tray_start` has no caller (`backend/systray.blood:388`). Also missing: full EWMH atom set (only modal/max-vert/max-horz/fullscreen are mapped, `x11_backend.blood:445-459`), X11 lid policy (`src/backend/x11/randr/lid.rs`), session env setup, wallpaper (`src/backend/x11/session.rs:125`), startup/subscription parity, full focus/visibility policy, and the draw-context surface beyond Xft text/rect/image. |
| `mouse/` (7,822) | `runtime/mouse_runtime.blood` 669 + X11 drag path in `x11_backend.blood` | **PARTIAL** | Missing: title drag and reorder, move-drop into the tiling tree, slop/region-selection drawing (`draw_window`; Rust `mouse/slop.rs:172`), bottom-bar drag gestures (`BottomBarDrag`), hot corners, hover offers, sidebar gestures, warp-target policy, aspect resize, and full button-binding coverage. Blood grabs only 7 mouse chords (`mouse_runtime.blood:375-387`) vs 58 compiled Rust buttons (`config/buttons.rs:28-101`); bar clicks are hit-tested instead, but shift/ctrl-scroll title reorder/scale are explicitly stubbed (`mouse_runtime.blood:305-320`). |
| `layouts/` (10,890) | `layout/layout.blood` 721, `layout_manager.blood` 351, `arrange.blood` 431 | **PARTIAL** | Tree core is present (assign, span solver with minimums, 3 presets, auto/force insertion, reconcile, resize, swap, promote, per-tag memory, master count, gaps). Missing: pointer insertion (hitboxes, preview, `place_tree_at_point`), placement-session operations (`cycle/step/center/resize/swap_keyboard_tree_placement`, `center_keyboard_tree_placement`), `resize_commands`/`resize_ops` parity, the `constraints.rs` module, z-order helpers, and tree-preset activation commands. Exact-name coverage of non-test layout functions: 35/246 (many are renamed, but the pointer/placement groups are genuinely absent). |
| `ipc/` (4,107) + `bin/` (1,561) | `ipc/ipc.blood` 837, `ipc/ipc_server.blood` 993, `ipc/ctl.blood` 900, `ctl/` 35 | **PARTIAL** | The server implements only part of the command set: see the IPC section below. Also: IPC wire format is JSON instead of Rust bincode (`ipc/ipc.blood:8-16` documents the break; Rust encodes with bincode at `src/ipc/mod.rs:260-274`), so Rust `instantwmctl` and the Blood WM cannot talk to each other. `backend` is hardcoded to `"x11"` in the IPC status (`ipc_server.blood:59,105`), even in nested sessions. |
| `config/` (5,653) | `config/config.blood` 580, `config_toml.blood` 780, `config_decode.blood` 440, `config_runtime.blood` 248 | **PARTIAL** | Missing: `includes` (Rust `config_toml.rs:1019-1085`; no "includes" anywhere in Blood), `[[tablet_buttons]]` (`config_toml.rs:163`), the legacy top-level `raise_floating_on_click` (`config_toml.rs:148`, merged at `config/mod.rs:276`; Blood only reads `[window]`, `config_toml.blood:144`), and `deny_unknown_fields` validation (Rust rejects unknown keys in 7 structs; Blood silently ignores them despite the comment at `config_toml.blood:5`). The keysym name table is a finite hand-written list (`config_decode.blood:11-115`, ~90 names) with wrong values (`insert` → 65360 which is Home; `kp_0`/`kp_1` and `kp_4..kp_9` map to the wrong keypad keysyms; `xf86kbdbrightnessup` → an audio keysym), while Rust resolves XKB names. Runtime config sections: Blood covers window/bar/layout/tags/animations/focus/cursor/fonts/systray; missing `colors.*` and `keyboard.*`, and `input.*`/`monitors.*` are accepted but change nothing (`config_runtime.blood:120-124`). |
| `bar.rs` (485) + `bar/` (5,607) | `ui/bar.blood` 1,784, `bar_runtime.blood` 635, `status_source.blood` 391, `paint.blood` 104 | **PARTIAL** | Present: tag cells (including baseline + next-empty policy), title/status/tray hit slots, i3bar parsing, click events, status source/clock fallback, paint list, hover. Missing: the layout-menu UI (`bar/layout_menu.rs`, 535 lines), bar image support, the `BarChange` invalidation/coalescing model (no `BarChange` in Blood), and tray integration into the scene beyond layout math. |
| `systray/` (5,304) | `backend/systray.blood` 563, `sni.blood` 654, `dbus.blood` 654, `dbus_runtime.blood` 762 | **PARTIAL** | SNI discovery/menu model is wired into the runtime, but: XEmbed tray is not wired (`TrayRequest` no-op; helpers uncalled), themed icon lookup is absent (only `NewIconThemePath` is subscribed), no DBusMenu presentation backend, no instantmenu tray embedding, no icon-theme search path. |
| `client/` (5,002) | `wm/manage.blood` 295, `wm/rules.blood` 242, `wm/floating.blood` 519 | **PARTIAL** | Missing: `update_transient_for`/transient stacking, re-applying rules on property changes, `show_window`/`hide_for_user` split, `scale_client`, close-preview, and `rule.monitor` is parsed but never applied (Rust moves the client at `client/rules.rs:557-575`; no use of `r.monitor` in `wm/rules.blood` or `wm/manage.blood`). Pending launch/startup-id matching is only a model (`wm/rules.blood:186-197`). |
| `types/` (7,444) | `core/types.blood` 545 (+ type definitions spread over `model.blood`, `config.blood`, `ipc.blood`) | **PARTIAL** | Blood keeps only backend-neutral geometry/tag/mod/keysym/color/hint types in one file. Missing from the port relative to Rust: the full `Modifier`/`ModifierNameError` model, `KeysymNameError`, the complete keysym constant table, monitor z-order/tag-state helpers, client iterators, button/command types, and the X atoms types (those are in the backend). Exact-name coverage 81/361 including tests. |
| `core_state.rs` (1,159) + `core_state/` (2,489) | `core/core_state.blood` 166 | **PARTIAL** | Present: mode enum, placement session, pending hides, status override, overview-saved view, keyboard layout index. Missing: hot corners, hover/interaction state, gesture state, interaction outline, keyboard MRU state, `DerivedState`/layout-work targets, `BindingConfig`, mode transition handling (`handle_mode_transition`), and the whole interactions/ subtree. |
| `shortcuts/` (2,982) | `portal.blood` 476 | **PARTIAL** | Rust implements the *backend* of `org.freedesktop.impl.portal.desktop.instantwm` (export, validation against WM keybinds, store, prompt UI). Blood implements a *client-side* GlobalShortcuts model instead (`portal.blood:6-21` explicitly notes the role change). Missing: the portal backend interface export, shortcut persistence (`store.rs`), and the prompt UI. |
| `monitor.rs` (1,240) + `backend/output{,/allocation,/intent,/lid}.rs` (1,306) | `backend/monitor_policy.blood` 464 (planning) + `model.blood`/`actions.blood`/`wayland_drm.blood` | **PARTIAL** | Monitor selection, spatial `id_in_direction`, `monitor_at_pointer`, `transfer_client`, `focus_monitor`, `resolve_monitor_selector`, `move_to_monitor_and_follow`, `apply_monitor_config`, `refresh_monitor_layout` and `resync_monitor_ui_metrics` are not present as a management layer. Output allocation/compaction planning exists in `monitor_policy` and `wayland_drm` (DRM path only), and lid policy only on the DRM path. `select_monitor`/`send_to_monitor` exist in `wm/actions.blood:82-108`, but the configuration application path is absent. |
| `output_mirror.rs` (1,016) | `backend/monitor_policy.blood` 464 | **PARTIAL** | Mirror declaration parsing and the fit ladder are ported (`monitor_policy.blood:117-430`), but `plan_outputs` has no caller outside its tests, so no backend ever applies a mirror. No CRTC mirroring in `x11_host.c`, no output-management apply on Wayland. |
| `floating/` (2,144) | `wm/floating.blood` 519 | **PARTIAL** | Present: placement toggles, center, snap advance, fullscreen transitions, scratchpad promote/show/hide/toggle/restore, edge geometry. Missing: named scratchpad show/hide/all/resize, `finish_scratchpad_hides`, `collect_scratchpad_info`, `reset_snap`/`change_snap`, `set_window_mode`, and the hide-all/show-all paths used by IPC. |
| `menu.rs` (696) + `menu_presenter.rs` (285) | `ui/menu_ui.blood` 335 | **PARTIAL** | The menu model and presenter helpers exist, but the event-driven instantmenu child-process host is not ported and the model is not wired into the runtime. |
| `window_menu.rs` (287) | `wm/menus.blood` 306 (shared) | **PARTIAL** | Window switcher model exists (`menus.blood:237-259`) but has no caller; the `window_menu` action instead spawns `instantwm-window-menu`, a binary that exists in neither repo (`wm/actions.blood:809-810`). |
| `window_properties.rs` (642) | `wm/menus.blood:282` (model only) | **PARTIAL** | Only a properties menu model exists; no editor UI/interaction, and the action spawns `instantwm-window-properties`, which does not exist (`wm/actions.blood:811`). |
| `tags/` (1,992) | `wm/tags.blood` 228 | **PARTIAL** | View ops, client tagging, shift, sticky, distribute and naming are present (bar tag-cell policy is also ported in `ui/bar.blood:192-267`). Missing: the send-to-monitor transfer planner (tiled vs floating strategy, `tags/send_mon_impl.rs`), tag-label helpers beyond `display_label`, and per-tag focus bookkeeping details. |
| `overview.rs` (823) | `wm/overview.blood` 398 | **PARTIAL** | Present: card order, weighted grid, neighbor navigation, hover-at-point, confirm/toggle, z-order, eligibility. Missing: card gestures (`begin_card_gesture`/`update_card_gesture`/`finish_card_gesture`, `src/overview.rs:182-265`) and `follow_focus` reconciliation. |
| `focus.rs` (806) | `wm/focus.blood` 364 | **PARTIAL** | Present: resolution, modal redirect, commit, stack cycling, directional focus with edge policies, activation. Missing: hover focus (`apply_hover_focus`), raise-floating-on-click, select-monitor-at-pointer, wrap-direction focus, focus transition/refresh machinery, and modality updates. |
| `keyboard.rs` (559) | `core/keyboard.blood` 160 | **PARTIAL** | Binding scopes, placement chord rules, numlock cleaning and passive bindings are present. Missing: the Alt-Tab MRU helper (`alt_tab_key`, no `alt_tab`/MRU code in Blood) and several binding-table details inside `handle_keysym`. |
| `keyboard_layout.rs` (196) | `core/keyboard_layout.blood` 183 | **PARTIAL** | The layout list model matches, but applying a layout spawns `setxkbmap` (`keyboard_layout.blood:59-97`) instead of driving the backend XKB keymap (Rust `ctx.apply_keyboard_layout`, `keyboard_layout.rs:47`). This does nothing on the Wayland backends. |
| `runtime.rs` (556) | `runtime/runtime.blood` 1,294 | **PARTIAL** | Blood's runtime is the whole event loop, so the shared Rust tick helpers are not a 1:1 match: pending-work ordering, monitor-config/input-config/cursor apply queues, layout-work targets and animation frame interval policy are not all represented. Key grabs are re-installed only on `MappingNotify` (`runtime.blood:279-283`), not after reload. |
| `reload.rs` (200) | `wm/desktop.blood:366-397` + `ipc/ipc_server.blood` | **PARTIAL** | Blood reloads config + normalizes mode + re-runs `exec`. Missing: keyboard-layout re-init, status-source restart when `status_command` changes, monitor/input/cursor config apply queues, EWMH desktop property update, key-grab refresh, bar appearance invalidation and focus refresh (Rust `reload.rs:14-66`). |
| `hooks.rs` (326) | `wm/desktop.blood:90-234` | **PARTIAL** | Snapshot/diff/dispatch are present and wired, but hook actions run without `INSTANTWM_HOOK_EVENT`/`INSTANTWM_MONITORS`/`INSTANTWM_MONITOR` because Host Env has no setter (`runtime/runtime.blood:946-949`; Rust `hooks.rs:75-130` sets them on the spawned process). |
| `startup/` (294) | `core/startup.blood` 147 + `wm/desktop.blood` | **PARTIAL** | CLI flags, backend auto-detection, config path, autostart and exec/exec_once are present. `--print-config` prints a short hand-written template (`startup.blood:77-146`) instead of the full generated schema template (`config_toml.rs:911-1010`), so it omits keybinds, rules, hooks, modes, monitors and tablet sections. |
| `toggles.rs` (337) | `wm/actions.blood`, `wm/tags.blood` | **PARTIAL** | toggle_bar, toggle_sticky, toggle_locked, unhide_all and global bottom-bar visibility exist. `toggle_bottom_bar [toggle|on|off]` ignores its argument and always toggles (`wm/actions.blood:244-256`); Rust parses `ToggleAction`. |
| `actions/` (2,252) | `wm/actions.blood` 1,099 | **PARTIAL** | Catalog is 110 names vs Rust's 111: `view_tag` is absent (`named.rs:278`; catalog `actions.blood:931-1043`). Stubs: `draw_window` just re-emits the current geometry (`actions.blood:657-668`) instead of interactive draw; `window_menu`, `window_menu_reverse`, `window_properties`, `layout_menu` spawn non-existent helper binaries (`actions.blood:439,809-811`); `set_mode placement` is a reserved no-op (`actions.blood:103-106`). Overview policy diverges on 20+ actions (e.g. `focus_last` Preserve vs Rust Cancel, `focus_stack` Cancel vs Rust Preserve, `prev_keyboard_layout` Confirm vs Preserve, all `placement_*` Preserve vs Confirm). |
| `contexts.rs` (997) + `backend/mod.rs` (202) | `runtime/backend.blood` 165 | **PARTIAL** | The Backend effect service has 17 operations vs WmCtx's 55 public functions. Not in the seam: `apply_keyboard_layout`, `apply_monitor_configs`, `reconcile_bars`, `refresh_key_grabs`, `set_wallpaper`, `update_ewmh_desktop_props`, `get_input_devices`, `list_display_modes`, interactive `move_resize`, cursor warping to clients, window animations, modal keyboard, `sync_client_list`, tag property sync. |
| `util.rs` (199) | `runtime/runtime.blood` spawn helpers | **PARTIAL** | `spawn` and detached children exist. Missing: process-group signalling, async child reaping, executable checks, and launch-environment preparation (startup id / DISPLAY / WAYLAND_DISPLAY etc.). |
| `geometry.rs` (461) | `core/types.blood` + `layout/arrange.blood` | **PARTIAL** | Basic rect algebra and gaps are present. Missing (exact names): `constrain_size`, `enforce_minimum`, `with_size_hints`, `with_layout_bounds`, `with_interactive_bounds`, `clamp_position`, `clamped_size_to`, `constraints_prefer_floating`, `contains_resize_border_point`, `manhattan_distance`, `subtract`, `intersects_other`, `is_at_top_middle_edge`, and the MoveResizeOptions helpers. |
| `animation.rs` (356) | `runtime/runtime.blood:1119-1294` | **PARTIAL** | Geometry interpolation, easing, duration policy and distance threshold are ported. Missing: `LayoutPreviewAnimation` (keyboard placement preview), spawn animation, tag-slide animation (`scroll_view_with_slide`), and the fixed-distance start-rect policy (`animation.rs:27-230`). |
| `model.rs` (903) | `core/model.blood` 904 | **PORTED** | All model behaviour is present; the API is index/lookup-based instead of Rust's reference-based accessors (e.g. `client_location` instead of `client_mut`, iterators replaced by direct `Vec` access). |
| `ipc_types.rs` (727) | `ipc/ipc.blood:140-640` | **PORTED** | All 25 `IpcCommand` variants, every sub-command variant (Monitor 6, Config 6, Scratchpad 7, Keyboard 8, Tag 3, PendingTmpRule 3, Window 5, Test 4, Input 8), all 21 `Response` variants and the value structs exist. Documented type simplifications and the JSON-only wire format (`ipc.blood:8-45`). |
| `constants/` (26) | `runtime/runtime.blood` | **PORTED** | Animation constants are present (`DEFAULT_ANIMATION_MS`, distance threshold, frame interval). |
| `wm.rs` (65) | `core/model.blood` + `core/core_state.blood` | **PORTED** | The `Wm<B>` wrapper role is filled by `CoreState` + the `Backend` effect service; backend kind is passed as a string. |
| `lib.rs` (54) + `main.rs` (3) | `main.blood` 231 | **PORTED** | Module wiring is replaced by the package layout; the entry point parses the CLI, prints help/version/actions/config, auto-detects the backend and runs the shared session. |
| `test_support.rs` (228) | `runtime/backend.blood` FakeBackend + per-test helpers | **PORTED** | Equivalent test scaffolding: a `FakeBackend` implementing the effect service, plus host selftests for X11/Wayland. |

---

## Cross-cutting surfaces

### Named actions (`actions/named.rs` vs `action_catalog()` + dispatcher)

- Catalog: **110 Blood / 111 Rust**. The only missing name is `view_tag` (Rust `named.rs:278`, takes a 1-based tag number). Blood still supports `KeyAction.ViewTag` from keybinds (`wm/actions.blood:833`), just not the named action.
- Dispatcher: every one of the 110 catalog names has a match arm (verified by diffing the catalog against the arms). But an arm is not parity:
  - `draw_window` (`wm/actions.blood:657-668`) only emits a Configure with the window's current geometry. Rust runs an interactive pointer draw (`mouse/slop.rs:172`).
  - `window_menu`, `window_menu_reverse`, `window_properties` (`:809-811`) and `layout_menu` (`:439`) spawn `instantwm-window-menu`, `instantwm-layout-menu`, `instantwm-window-properties` — none of these binaries exist in either repository. The in-process menu models in `wm/menus.blood` are never called.
  - `toggle_bottom_bar` ignores `[toggle|on|off]` (`:244-256`).
  - `set_mode placement` is a reserved no-op (`:103-106`).
  - `inc_gaps`/`inc_master_count` silently use 0 when the numeric arg fails to parse (Rust returns an error).
- Overview transitions: Rust has 44 explicit entries (9 Cancel, 31 Preserve, rest Confirm). Blood encodes 9 Cancel and 49 Preserve. Concrete divergences: `focus_last` Preserve (Rust Cancel), `focus_stack` Cancel (Rust Preserve), `prev_keyboard_layout` Confirm (Rust Preserve), and `placement_*`, `window_menu(_reverse)`, `window_properties`, `draw_window` Preserve (Rust default Confirm). See `named.rs:159-278` vs `wm/actions.blood:17-38`.

### IPC commands (`ipc_types.rs` vs `ipc.blood` / `ipc_server.blood`)

Type layer: complete (see table). Server behaviour (`ipc_server.blood:553-681`, query fallback `ipc.blood:807-835`):

| Command | Blood | Notes |
|---|---|---|
| Status, Reload, RunAction, UpdateStatus | handled | Rust `src/ipc/mod.rs:314-345` |
| Tag (List/Name/Reset) | handled | |
| LayoutList, LayoutStatus, ListModes, ListKeybinds | handled | |
| GetTheme, ListThemes | handled | |
| PersistConfig, PersistMonitor, PersistKeyboard, PersistInput | partially handled | TOML patching; `unset` edit unsupported (`ipc_server.blood:393`); monitor config is written but not applied |
| Monitor | partial | `List`, `Modes`, `Switch` only when the selector is a direction or `focused`; `Next`, `Prev`, `Set` unsupported; an output-name selector is rejected |
| Window | partial | `List`, `Info`, `Focus`, `Close`; `Resize` unsupported |
| Config | partial | `Get`, `List`, `Set`, `Toggle`; `SetMany`, `Unset` unsupported |
| Keyboard | partial | `List` only; `Status`, `Next`, `Prev`, `Set`, `Add`, `Remove`, `SwapEscape` unsupported |
| Input | partial | `List`, `Devices` only; all pointer mutations unsupported |
| Scratchpad | partial | `Status` only; `Show`, `Hide`, `Toggle`, `Resize`, `Create`, `Restore` unsupported |
| PendingTmpRule | **unsupported** | Add/List/Cancel return `unsupported: pending_tmp_rule`, although the model exists in `wm/rules.blood:186-243` |
| Wallpaper | **unsupported** | No backend setter in Blood |
| SetTheme | **unsupported** | No arm in `route_command`; Rust `theme::set_theme` |
| Test | **unsupported** | Rust `src/ipc/test.rs` |

Additionally the wire format is JSON rather than bincode (`ipc.blood:8-16` vs `src/ipc/mod.rs:260-274`): the two implementations are not interoperable, and the ctl client is the only client that works with the Blood WM.

### Configuration (`config_toml.rs` vs `config_toml.blood` / `config.blood`)

Sections parsed in both: `theme`, `[colors]`, `[fonts]`, `[window]`, `[bar]`, `[layout]`, `[tags]`, `[focus]`, `[animations]`, `[cursor]`, `[systray]`, `[keyboard]`, `[input.<id>]`, `[monitors.<name>]`, `[[rules]]`, `[[hooks]]`, `[[keybinds]]`, `[[desktop_keybinds]]`, `[modes.<name>]`, `exec`, `exec_once`, `status_command`, `disable_default_desktop_keybinds`.

Missing in Blood: `includes` (multi-file config), `[[tablet_buttons]]`, the legacy top-level `raise_floating_on_click`, and `deny_unknown_fields` rejection (typos are silently ignored; Rust errors). Within sections, all MonitorConfig, InputConfig, BarConfig, SystrayConfig, KeyboardConfig, WindowConfig, TagsConfig, LayoutConfig, AnimationConfig, CursorConfig, FocusConfig and Rule fields were checked and are present. Defaults checked for tags (20), tag slots (9), gaps, resize step/weight/edge fraction match Rust.

### Default keybinds (`config/keybindings.rs` vs `config_decode.blood`)

Counted chord entries: **177 global / 29 desktop / 29 placement on both sides** (Rust `keybindings.rs:52-201,202-241,243-274`; Blood `config_decode.blood:166-320,322-358,360-389`). Named-action bindings: 91 on both sides (Rust `CloseOrPowerOff` is the action named `shut_kill`, which is the name Blood uses); spawn bindings: 32 on both sides. One content divergence found: keysym `0x1008FFB2` (XF86AudioMicMute) is bound to mic mute in Rust (`keybindings.rs:181`) but to `ins assist run vm` in Blood (`config_decode.blood:300`). Keysym spellings otherwise differ in encoding (numeric vs `XK_*`), so a full chord-by-chord diff was not attempted.

### Default rules

15 compiled rules on both sides, same classes and float behaviours (Rust `config/rules.rs:25-74`; Blood `wm/rules.blood:104-118`): Pavucontrol, Onboard, floatmenu, Welcome.py, Pamac-installer, xpad, Guake, wl-copy, instantfloat (center), org.instantos.scratchpad.default, kdeconnect.daemon, Panther (fullscreen), org-wellkord-globonote-Main, Peek. Rule *matching* fields all exist in Blood; `rule.monitor` is not applied.

### Themes

7 themes on both sides: classic, catppuccin latte/frappe/macchiato/mocha, nord, gruvbox (Rust `config_toml.rs:352` ColorTheme; Blood `config.blood:9-11`). The `[colors]` override schema (tag/window/close_button/border/status, normal+hover) is fully parsed in Blood (`config_toml.blood:739-780`).

### System tray protocols

- StatusNotifierItem (D-Bus): watcher registration, item discovery, icon pixmaps, DBusMenu row model and tray menu presentation exist (`sni.blood`, `dbus_runtime.blood`), but themed icon lookup and a full DBusMenu export are missing.
- XEmbed (X11): protocol helpers, manager window, docking and layout exist (`backend/systray.blood`), but nothing is wired: the runtime drops dock requests (`runtime.blood:791-793`) and no code calls `tray_start`/`tray_dock_icon`.

### Man page and README

- Man page: Rust `instantwm.1` is 313 lines documenting OPTIONS, USAGE (status bar, keyboard and mouse commands), CUSTOMIZATION, KEYBIND CONFIGURATION (modifiers and keys tables), SEE ALSO/ISSUES/BUGS. Blood `instantwm/instantwm.1` is 69 lines with OPTIONS, CONFIGURATION, KEYBINDINGS, IPC, ENVIRONMENT and FILES: it omits the keyboard/mouse command reference and the modifier/keys tables.
- README features: the Blood README describes the port but does not carry the Rust feature list. Checking the Rust list against the code: hybrid tiling/floating ✔, keyboard ✔, mouse workflows ✘ (partial), start menu ✔ (bar button), desktop bindings ✔, multi-monitor ✔ (selection) / ✘ (configuration), tag system ✔, overview ✔ (partial), edge scratchpads ✔ (partial), drag windows by title ✘, drag windows onto tags ✔ (tag drag exists), Rio-like drawing ✘, animations ✘ (geometry only), hover indicators ✔ (bar only), status markup ✔ (parsed, not rendered on either side), color indicators ✔.

---

## Blood-only modules (reverse direction)

| Blood module | Lines | Note |
|---|---:|---|
| `backend/x11.blood` + `x11_host.c` | 514 + 1,919 C | Flat extern X11 host (69 `wm_*` functions: xcb connection, properties, grabs, Xft text, bar/tray windows). No Rust counterpart as a separate module; it is the FFI substrate for `backend/x11/`. |
| `backend/wayland.blood` + `wayland_host.c` | 419 + ~8,900 C | Nested compositor host (58 `wmwl_*` functions): compositor/shm/seat/xdg-shell/layer-shell/data-device globals, EGL/GLES2 composition, plus the DRM entry points at the end of the C file. Replaces Smithay; much smaller than `backend/wayland/`. |
| `dbus.blood` + `dbus_host.c` | 654 + 844 C | Flat libdbus host and message/iterator model. Rust uses zbus directly inside systray/portal instead. |
| `dbus_runtime.blood` | 762 | Live tray + portal connections and a bounded per-tick pump. Splits Rust's `status_notifier` worker and portal code differently. |
| `sni.blood` | 654 | StatusNotifierItem model, pixmap decode, menu rows. Port of `systray/status_notifier/{icon,menu,watcher,discovery}`. |
| `portal.blood` | 476 | GlobalShortcuts **client** state machine. Rust `shortcuts/` is the portal **backend**. Role divergence, not a straight port. |
| `wayland_drm.blood` | 1,082 | DRM/KMS session policy + backend layer (libseat/udev/libinput/GBM/atomic/VT state machine, lid policy, input mapping). Port of parts of `backend/wayland/runtime/drm/`, `render/drm/`, `backend/output/`. Hardware paths are TODO(hw). |
| `backend/monitor_policy.blood` | 464 | Pure output/mirror planning from `output_mirror.rs`, `monitor.rs` and `backend/x11/randr/policy.rs`. Currently dead code outside tests. |
| `runtime/backend.blood` | 165 | The `Backend` effect service + `FakeBackend` + TextMetrics. Replaces the `WmCtx` dispatch seam. |
| `config/config_decode.blood` | 440 | Keybind decoding, default key tables, keysym name table, binding merge. Port of `config/keybind_config.rs` + `config/keybindings.rs`. |
| `ui/paint.blood` | 104 | Backend-neutral paint display list shared by bar scene and renderers. |
| `ui/status_source.blood` | 391 | Status command child, i3bar stream ingestion, click events, clock fallback. |
| `ipc/ctl.blood` + `ctl/` package | 900 + 35 | `instantwmctl` client parser/formatter and a separate `ctl` package entry. Replaces `src/bin/{instantwmctl.rs,ctl/}`. |
| `wm/desktop.blood` | 397 | Desktop integration: exec/autostart, monitor hooks, persisted TOML edits, reload. Splits `startup/`, `hooks.rs`, `reload.rs`, `config/persist.rs`. |

---

## Next 10 things to port (ranked by user-visible importance)

1. **IPC mutation commands** (`ipc/ipc_server.blood:553-681`): scratchpad Show/Hide/Toggle/Resize/Create/Restore, Keyboard Next/Prev/Set/Add/Remove, Monitor Next/Prev/Set, Window Resize, Input pointer settings, PendingTmpRule, SetTheme, Test, Wallpaper, Config SetMany/Unset. Today `instantwmctl` can query but most mutations answer `unsupported`.
2. **Systray wiring**: handle `TrayRequest` and call the XEmbed helpers; integrate SNI items into the bar; add themed icon lookup and a DBusMenu presentation backend (`runtime.blood:791-793`, `backend/systray.blood:388`, `sni.blood`).
3. **Pointer/mouse workflows**: drag-to-tile insertion, pointer insertion hitboxes, placement session operations, interactive draw (`draw_window`), title drag/reorder, slop selection, bottom-bar gestures (`mouse/`, `layouts/tree/insertion_*`, `layouts/manager/pointer.rs`, `layouts/placement_session.rs`).
4. **Monitor configuration application**: apply `plan_outputs` in the X11 and Wayland backends (RandR CRTCs, output-management), plus hotplug policy, lid handling on X11, and wallpaper setting (`monitor.rs`, `output_mirror.rs`, `backend/monitor_policy.blood:233` has no caller).
5. **Menus**: wire the window-switcher/layout/property models to a real presenter (instantmenu) and stop spawning `instantwm-*` binaries that do not exist; port the window-properties editor (`menu.rs`, `window_menu.rs`, `window_properties.rs`, `bar/layout_menu.rs`).
6. **Wayland protocol surface**: clipboard/data offers, layer-shell exclusive zones, popup constraint math and grabs, XWayland, output management, ext-workspace/foreign-toplevel, idle inhibit, session lock, screencopy/image capture, presentation-time, xdg-activation, fractional scale (`backend/wayland/`).
7. **Named-action parity**: add `view_tag`; implement real `draw_window`; fix `toggle_bottom_bar on|off`; align overview transition policy (20+ actions differ).
8. **Rules and config fidelity**: apply `rule.monitor`, support `includes`, `[[tablet_buttons]]`, the top-level `raise_floating_on_click`, reject unknown TOML keys, and finish the keysym table (`config/`, `client/rules.rs:557`, `config_toml.rs:148,163,1019`).
9. **Overview polish**: card drag gestures and follow-focus reconciliation (`overview.rs:182-265`).
10. **Animations and bar polish**: spawn/tag-slide/layout-preview animations, `BarChange` invalidation coalescing, layout-menu UI, and status/tray image rendering (`animation.rs`, `bar/`).

Honourable mentions: hook environment variables, reload side effects (key re-grab, status restart, monitor/input/cursor apply), and the incomplete `--print-config` template.
