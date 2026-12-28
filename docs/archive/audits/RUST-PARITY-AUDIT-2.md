# Rust → Blood parity audit 2: function and behaviour level

Audit date: 2026-12-24.

| Input | Revision | Snapshot |
|---|---|---|
| Rust original (read-only) | `dc307359` | `src/` 139,606 lines |
| Blood port (`wt/audit2`) | `d582511` (Blood 0.0.22) | 62 production `.blood` files, 37,654 lines; 55 test files, 25,451 lines; 28 host `.c` files, 22,600 lines |
| Previous audit (`docs/architecture/PARITY.md`) | `cfd004c` | 53 commits behind `d582511` |

Scope: static audit, no source edits and no Blood runtime commands. Line
references are relative to the repo roots (`instantwm/...` in Blood,
`src/...` in Rust) at those revisions. This document is the companion to
`docs/architecture/PARITY.md`; it supersedes the rows and claims marked "Audit 2" there.
Everything here is evidence-based code inspection; items marked "UX question"
are behaviour where the Rust contract is clear but the right product decision
is worth confirming before encoding it in tests.

**Status update (branch `wt/focus`, 2026-12-24, base `9ba90f9`):** the
focus/hover wave landed H1, H2, H3 and the focus side of M5; the original
evidence rows below are retained as the audit snapshot. Implemented:
`finalize_view_change` + state view/tag wrappers (`wm/tags.blood:253-356`),
focus transaction helpers/Tracking `last_client` (`wm/focus.blood:173-275`),
modality reconcile (`wm/focus.blood:240-275`), `should_hover_focus` /
`apply_hover_focus_state` (`wm/focus.blood:610-710`), hide/show/scratchpad
focus wrappers (`wm/manage.blood:305-345`, `wm/floating.blood:566-860`),
modal property/client-message reconciliation (`runtime/runtime.blood:1385-1425`),
and runtime/IPC call-site wiring. Verified by `wm/focus_parity_tests.blood`,
`runtime/hover_policy_tests.blood`, `runtime/focus_runtime_tests.blood`; full
VM 775/1111 executed (336 refused) and native 1099/1111 executed (12 refused),
0 failures, release build ok. Residual: root EWMH desktop properties (H7),
full overview card state/restore (H9), move/drop/snap (H4/H5), and
`show_window`/hide protocol `WM_STATE` writes (H8).

**Status update (branch `wt/ewmh`, 2026-12-24, base `c001aa4`):** the X11
protocol wave landed H7 (EWMH/ICCCM property surface), H8 (visibility
transactions) and the X11 session-environment half of M14; the original
evidence rows below are retained as the audit snapshot. Implemented:
`ewmh_snapshot` (`wm/tags.blood`), `Backend.sync_ewmh`/`apply_visibility`/
`sync_modal_atom` (`runtime/backend.blood`, `runtime/runtime.blood`),
`_NET_SUPPORTED`/`_NET_SUPPORTING_WM_CHECK`/desktop geometry/names/viewport/
workarea/client list/active window plus client `_NET_WM_DESKTOP`/
`_NET_CLIENT_INFO`/`WM_STATE` mirroring (`backend/x11/x11_backend.blood`),
`WM_TAKE_FOCUS` delivery, ordered server-grab offscreen parking with
Map/Unmap notification suppression (`x11_window.c`), hide/show `WM_STATE`
Normal/Iconic and restored geometry/stacking, and X11 session environment
export (`session.blood`, `x11_core.c`). Verified by VM/native tests in
`backend/x11/x11_backend_tests.blood`; VM 779/1124 executed (345 refused),
native 1112/1124 executed (12 refused), 0 failures, release build ok. Residual: X11 lid/RandR policy (H12),
overview restore (H9), move/drop/snap (H4-H5), and the non-X11-env M14 items
(`--print-config`/startup launch metadata/`INSTANTWM_SOCKET`).


**Adversarial X11 hardening follow-up (branch `wt/advx2`, 2026-12-25, base `5e6e2b5`):**
Fixes the pending `docs/audits/ADVERSARIAL-X11.md` §4 items owned by the X11/client
files: `ManagedWins` 128 -> 1024 + warn-once, `PendingUnmaps` 32 -> 256 +
two-notify retirement + destroy/withdraw cleanup, Rust `kill.rs` XKillClient
fallback for known delete-less `WM_PROTOCOLS` (unreadable/missing stays
no-op), `sane_floating_spawn_rect` + `WindowProps.position_explicit`
(USPosition/PPosition) spawn policy, and incremental EWMH root/per-client
property cache (100-window test: 2698 ms settle, one-client change 2 sync
round trips vs 208 baseline, cache invalidated on destroy/withdraw/map).
Pre-map `_NET_WM_STATE_ABOVE`/`BELOW` was re-checked against Rust: native X11
ignores them (no atoms/handling in `startup.rs`/`properties.rs`), so Blood
keeps safe ignore and records a UX question rather than inventing stacking;
aspect hints were already resolved on `wt/hints`. Residual:
`SizeHints.constrain` overflow remains in `core/types.blood`, and O(N²)
per-map arrange/animation/bar repaint scaling remains outside the EWMH write
cache. Tests/evidence in `docs/audits/ADVERSARIAL-X11.md` §4-§5
(`backend/x11/adversarial_x11_tests.blood`, `backend/x11/x11_backend_tests.blood`).

**Config/reload/print-config/keysym wave update (branch `wt/config`, 2026-12-24, base `c001aa4`):**
H10 (as far as the allowed files permit), H11, the `--print-config` part of
M14 and M15 are implemented; original evidence rows below remain the audit
snapshot. Implemented:
- H11: runtime registry/get/set/list covers all scalar sections plus
  `colors.*` leaf paths, `keyboard.*`, `input.<id>.<field>` and
  `monitors.<id>.<field>` with strict validation, atomic map writes,
  auto-created entries, fatal mirror checks and readable/listable
  `tags.names`/`tags.icons`; `ConfigEffect` mirrors Rust section policy and
  is returned by `config_set_runtime_field`/`config_toggle_runtime_field`.
  Named actions and IPC Config/Input paths apply effects to state (bar
  policy/overrides, monitor UI metrics, keyboard layout re-apply spawn) and
  runtime tick applies monitor config; `Config Unset` keeps Rust's
  `config unset requires --persist` rejection while `PersistConfig
  Set/SetMany/Toggle/Unset` validate before writing, apply live and inherit
  unset values from disk/includes. Residual: Cursor theme/size patches are
  stored/effect-modelled but need Backend/host apply ops (Input apply landed
  on `wt/inputapply`); font rasterizer reload needs the X11/Wayland host
  `fonts_load` seam; keyboard layout apply still uses `setxkbmap` (H13);
  custom `[colors]` overrides are
  not projected through `Backend.set_colors(theme)`; `window.decor_hints`,
  animation preview switches and per-monitor `tag_slots` renderer consumers
  remain pending (M10/bar runtime). `window.ffm_float` and
  `systray.menu_backend` were already wired.
- H10: `wm/desktop.blood reload_config` uses include-aware
  `load_config_at`, records `config_errors` and keeps the active config on
  failure; IPC `Reload` re-emits `exec`, re-applies the keyboard layout and
  resolves focus; runtime `apply_reload_side_effects` resyncs monitor UI
  metrics and pushes the theme palette; a `status_command` change sets
  `IpcServer.pending_status_restart` and the runtime tick closes/restarts
  the status source. Residual: root EWMH desktop-property update has no
  writer yet (H7, report call site on reload); host font reload and cursor
  theme/size apply need Backend/host seams (input apply landed on
  `wt/inputapply`; Wayland/DRM keymap install on `wt/keymap`).
- M14 (`--print-config` part): `config_template` now emits the full default
  `UserConfig`-shaped TOML (theme, flags, empty keybind/desktop/rules/exec/
  hooks/tablet arrays, all scalar sections, empty keyboard layouts,
  `[input]`/`[monitors]`/`[modes]`, complete `[colors]` tables) and
  `apply_colors` accepts Rust's `normal` spelling plus legacy `no_hover`;
  golden tests assert valid TOML and decoder round-trip. X11 session
  environment export remains residual.
- M15: keysym names are a 2232-entry table generated from libxkbcommon's key
  name table (not hand-written), exact xkbcommon case-insensitive values
  verified for every entry by a native `wm_keysym_from_name` cross-check,
  plus `0x` numeric keysym spelling; non-XKB aliases `Enter`, `esc`,
  `pageup`, `pagedown` and `U+...` are rejected like Rust/xkbcommon.
  Unknown-key config diagnostics now include canonical hints (e.g.
  `unknown key 'Enter' (did you mean 'Return'?)`, plus `esc`→`Escape`,
  `pageup`→`Page_Up`, `pagedown`→`Page_Down`). Residual: direct runtime C
  calls would require threading a new host capability through pure
  config/startup callers (out of scope files); the table is generated from
  libxkbcommon and cross-checked natively.

**Input configuration apply wave update (branch `wt/inputapply`, 2026-12-25, base `4eb4e1c`, Blood 0.0.22):**
M12's input-apply half is implemented; original evidence rows below remain the
audit snapshot. Implemented:
- Backend seam: `Backend.apply_input_config(patches)` default no-op
  (`runtime/backend.blood`). Nested `WaylandBackend` encodes
  `scroll_factor_of` as 1/10000 fixed point (`wayland_scroll_factor_x10000`,
  `wayland_apply_input_config`) and calls `WlHost.set_scroll_factor`. DRM
  `WaylandDrmBackend` calls `drm_apply_input_config`, which queries
  `WlHost.drm_input_devices` on every apply and pushes each device's
  tap/natural-scroll/accel-profile/pointer-accel/left-handed settings through
  `WlHost.drm_input_config`; pure `drm_plan_input_configs`/`DrmInputCall`
  cover the host arguments and refreshed device lists. `drm_resolve_device_patch`
  now falls back to `InputCfgPatch.new()` (Rust `InputConfig::default()` tap
  enabled) instead of an all-unset patch. X11 keeps the no-op default because
  Rust X11 never consumes `work.input_config`; no unsupported XInput behavior
  was invented.
- Live wiring: `runtime/input_apply.blood` has a sorted-key fingerprint of all
  `InputCfgPatch` fields and `tick_input_config`; `Runtime.input_config_fp` is
  seeded from startup config and the loop calls the tick after config/reload
  ticks. `run_session` calls `session_apply_input_config` once at startup (old
  nested scroll/DRM startup calls removed) and the first tick is a no-op; IPC
  `Input`, `Config Set`/`SetMany`, reload and `PersistConfig Set input.*` all
  apply on the next tick only when changed. `ConfigEffect.Input` stays
  validation/storage-only (no immediate Effect).
- Tests: pure fingerprint/scroll encoding and DRM plan/resolver; native
  recording-backend IPC socket `Input.Tap`, all IPC Input commands, Config
  Set/SetMany, no-op repeats, reload changed/unchanged, startup-once, nested
  Wayland host seam and DRM no-session seam smoke. Failing-before (temporary
  disable of tick/session backend calls, sources restored): filtered native
  picked=30 executed=30 passed=27 failed=3 refused=0 — IPC
  Input/Config Set, reload and startup tests failed at backend call count
  `0 != 1` (log `/home/benjamin/stuff/.tmp/inputapply-failing-before.log`).
  Verification: `blood check` ok; full VM picked=1498 executed=979 passed=979
  refused=519 0 failures; full native release under Xvfb picked=1498
  executed=1486 passed=1486 refused=12 0 failures; release build ok.
- Residual/UX (details `docs/audits/QA-FINDINGS-INPUT.md`): X11 input commands remain
  config-only (Rust parity; UX question whether to add optional future XI2
  apply); DRM/libinput hardware verification TODO(hw); C hotplug applies last
  stored cfg until next Blood reapply; nested host scroll factor has no getter;
  `map_to_output` stored/fingerprinted but not applied to touch mapping;
  `PersistInput` remains disk-only until reload; apply lands on the next tick.

**Overview wave update (branch `wt/overview`, 2026-12-24, base `69b4522`):**
H9 is implemented. `OverviewState` carries `window_order`, per-window
`restore_geometry`, `active_window` and `last_pointer_position`
(`core/model.blood`, `core/core_state.blood`); entry snapshots pre-overview
geometry in Rust's first-tag/stack order, `overview_arrange` reconciles the
order and snapshots windows mapped during overview, and confirm/cancel restore
geometry (`Configure` effects), tags, focus and z-order in Rust order.
`overview_confirm` now wraps the unified exit path and has production callers
(toggle action, card tap, runtime confirm key). Hover and keyboard navigation
update only the overview-local selection (no `mon.selected` write, no
`FocusWin`), `focus_commit` reconciles it through
`overview_apply_follow_focus`, and action dispatch applies the Rust
confirm/cancel/preserve table with the 22 recorded policy divergences
corrected. Card gestures (`begin_card_gesture`/`update_card_gesture`/
`finish_card_gesture`) capture tap=select-confirm, predominantly upward
drag=graceful close, other drag=cancel; runtime press/motion/release drive
them, a close-preview outline tracks the armed threshold, and title/tag/other
pointer gestures are suspended while overview owns the pointer. Unmodified
Esc/Return/arrows/Tab in overview drive cancel/confirm/grid/cycle selection
locally. Verified by `wm/overview_tests.blood`, `wm/qa_regression_tests.blood`,
`wm/actions_tests.blood` and runtime pointer/keyboard tests in
`runtime/runtime_tests.blood`. Full VM: picked=1181, executed=814, refused=367,
0 failures; full native: picked=1181, executed=1169, refused=12, 0 failures;
release build ok. UX questions: (1) Rust `OverviewCardDrag` has no grid-slot
drag/reorder — horizontal/downward drags cancel; confirm whether reorder is
desired. (2) Plain Esc/Return/arrows/Tab act on overview even though Rust
desktop bindings would launch a terminal on Return, open rofi on Tab and
scroll/cancel on arrows; confirm this override is wanted.

**Monitor/output wave update (branch `wt/monitors`, 2026-12-24, base
`69b4522`):** H12 is implemented within the allowed files; the original
evidence rows below remain the audit snapshot. Implemented:
- X11 RandR: `OutputAssignment` now carries `refresh_hz`/`vrr` and a
  rotation-aware framebuffer rect; `plan_outputs_with_lid` overlays transient
  lid suppression. `monitor_apply_requests` resolves `mirror_of` explicitly
  (true clone at source rect/mode/orientation, centered 1:1 crop or disable
  through the Rust mirror fit ladder), selects modes by requested refresh
  (0.1 Hz tolerance), and `monitor_vrr_requests` maps `vrr` to the RandR
  `_VARIABLE_REFRESH` output property (`wm_randr_set_vrr`). `wm_lid_state`
  probes UPower `LidIsClosed` (cached); X11 lid policy ports
  `LidOutputPolicy`, `is_internal_connector`, suppression and saved-CRTC
  restore, and surfaces transitions as `.RandrChanged`. Planned scale stays
  assignment data with CRTC scale 1.0 (same as Rust X11, which cannot scale
  CRTCs).
- Wayland/DRM: `WaylandBackend.apply_monitor_config` projects resolution,
  refresh, scale, transform, position and enable through the nested host
  (`wmwl_apply_output_config`); `wmwl_outputs`/`outputs()` report transform,
  scale and refresh, and inactive outputs drop out of active outputs.
  `WaylandDrmBackend.apply_monitor_config` plans with `drm_monitor_plan` and
  applies enable/disable plus `LidPolicyState` suppression/restore and
  relayout/repaint through existing `wmwl_drm_set_output_enabled`; per-output
  DRM mode, position, transform and scale remain explicit **TODO(hw)** (no
  host CRTC modeset entry point in the allowed files). DRM lid transitions
  surface as `.RandrChanged`.
- Runtime/bar: `reconcile_monitors` keeps the model when outputs are empty
  (Rust sync), resyncs configured UI metrics for existing and hotplug
  monitors, seeds new monitors' bar policy/scale, returns `.KillWin` for
  removed monitor bars and `.Configure` for surviving bars whose rect/metrics
  moved; `paint_bars` reconfigures changed bar windows; `session.blood`
  applies monitor config at startup; per-monitor `tag_slots` resolves at bar
  render time (named > wildcard > `bar.tag_slots`). Monitor config applies at
  startup, on the config-fingerprint tick and on RandR/lid events for every
  backend.
- Tests: pure CRTC mirror/refresh/VRR/rotation planning and lid policy in
  `backend/common/monitor_policy_tests.blood`/`backend/x11/x11_backend_tests.blood`;
  native Xvfb RandR/apply + UPower probe; runtime hotplug metrics, bar
  reconfigure/destroy and empty-output preservation in
  `runtime/runtime_tests.blood`; per-monitor `tag_slots` in
  `ui/bar_runtime_tests.blood`; native nested Wayland output-config apply in
  `backend/wayland/wayland_tests.blood`; DRM plan/lid in `backend/drm/wayland_drm_tests.blood`.
  Full VM: picked=1185, executed=815, refused=370, 0 failures; full native:
  picked=1185, executed=1173, refused=12, 0 failures; release build ok.
- Residual/UX: X11 CRTC scale unmodelled (Rust parity, scale carried as
  data); nested Wayland advertises/reflects scale and transform but the host
  renderer composes unscaled/unrotated scene coordinates; DRM
  modeset/position/transform/scale hardware paths TODO(hw); Wayland
  `mirror_fit` contain/cover scaling still the X11-style fit ladder.

**Wayland render projection wave update (branch `wt/wlrender`, 2026-12-25,
base `7d0c834`):** implemented output scale/transform scene projection +
pointer round-trip, Rust `MirrorProjection` fit/contain/cover + renderer
mirror path, and surface buffer-transform rendering; details, failing-before
evidence, exact test counts and residuals are in `docs/architecture/PARITY.md` wave update and
`docs/architecture/PROTOCOLS.md` nested output rendering notes. New pure tests in
`backend/common/monitor_policy_tests.blood`, native pixel tests in
`wayland_render_tests.c` / `backend/wayland/wayland_tests.blood`; full VM picked=1452
executed=961 refused=491 0 failures, full native release 1452 picked/1440
executed/12 refused 0 failures, release build ok.

**Protocol semantic residuals wave update (branch `wt/proto4`, 2026-12-25,
base `4eb4e1c`):** closed the owned-file Wayland semantic residuals from
`docs/audits/ADVERSARIAL-WAYLAND.md` §4: buffer-transform fallback logical geometry
(`wayland_surface.c`), commit-time viewport `out_of_buffer`/fractional-source
validation (`wayland_desktop_ext.c`), i64/clamped xdg positioner solver +
extreme-value cross-check (`wayland_xdg.c` / `backend/wayland/wayland.blood`),
`xdg_popup.destroy` `not_the_topmost_popup` + reposition ordering/validation
and version-gated v4/v5 toplevel events, double-buffered layer-shell
`set_layer`, pointer-constraint activation/region/defunct state machine,
xdg-activation `already_used` on double commit/post-commit setters, and
shortcuts-inhibitor `active` event. Residuals: `xdg_wm_base` v5 and
`xdg_wm_base` v5 / `zwlr_layer_shell_v1` v4 global bumps are applied in `wayland_core.c`; `set_region(NULL)`
immediate-clear compatibility; shortcuts `inactive` has no recovery trigger
and ignores the single seat; layer `set_size(0,h)` leniency retained. Tests:
9 new native tests in `backend/wayland/protocol_more_tests.blood`; details and final
counts in `docs/audits/QA-FINDINGS-WL2.md`.

**Keyboard layout wave update (branch `wt/keymap`, 2026-12-24, based on
`69b4522`):** H13 is implemented. `core/keyboard_layout.blood` produces
`KeyboardLayoutPlan`/`XkbKeymapPlan` (`layout_plan`, `layout_plan_at`,
`layout_plan_argv`, `layout_keymap_plan`); actions, IPC keyboard/reload and
config runtime keyboard changes emit `.SetKeyboardLayout` routed by
`runtime.apply_effects` to `Backend.set_keyboard_layout`. X11 spawns
`setxkbmap` with the plan argv; nested Wayland/DRM call
`wmwl_set_keyboard_layout` (`wayland_input.c`) rebuilding the host keymap via
`xkb_keymap_new_from_names`, re-sending `wl_keyboard.keymap` to clients and the
input-method grab, updating WM keysym/shortcut translation and ignoring parent
keymap clobbering once configured. `run_session` applies the layout at startup
for x11/nested/drm. Verified by pure VM tests, action/IPC/config tests, native
X11 fake-setxkbmap argv test, native Wayland focused-client keymap/WM-keysym/
shortcut test, native DRM shared-host keymap test. Full VM: picked=1178,
executed=809, refused=369, 0 failures; full native: picked=1178, executed=1166,
refused=12, 0 failures; release build ok. Residual: DRM/libinput hardware paths
TODO(hw); X11 argv keeps Blood's split `-option` shape (same semantics).

**XWayland EWMH root wave update (branch `wt/xwlroot`, 2026-12-24, base `255c569`):**
QA finding 8 (nested XWayland root EWMH) is fixed without touching
`runtime/runtime.blood`: `WaylandBackend.sync_ewmh` forwards the existing
`ewmh_snapshot` through `wmwl_xwl_sync_ewmh` (`backend/wayland/wayland.blood`,
`backend/wayland/wayland_backend.blood`, `backend/x11/xwayland.blood`,
`wayland_xwayland.c`, `wayland_host.h`), deduped by snapshot hash and cached
in the XWM so a fresh or restarted Xwayland connection publishes before
`WM_S0` serves clients. The root publishes `_NET_SUPPORTING_WM_CHECK` (check
window with `_NET_WM_NAME` UTF-8 `"instantwm"`), the full Rust
`_NET_SUPPORTED` list, `_NET_NUMBER_OF_DESKTOPS`, `_NET_CURRENT_DESKTOP`,
`_NET_DESKTOP_NAMES`, `_NET_DESKTOP_VIEWPORT`, `_NET_DESKTOP_GEOMETRY`,
`_NET_WORKAREA`, `_NET_CLIENT_LIST` and `_NET_ACTIVE_WINDOW`; clients mirror
`_NET_WM_DESKTOP`, `_NET_CLIENT_INFO`, `_NET_WM_STATE`
(fullscreen/maximized/modal/hidden) and `WM_STATE`. Root
`_NET_CURRENT_DESKTOP`, `_NET_WM_DESKTOP`, `_NET_ACTIVE_WINDOW` (including
root-addressed targets) and `_NET_WM_STATE` ClientMessages decode into the
existing runtime path; override-redirect menus, selection/clipboard and
existing XWayland controls are unchanged, and adoption hints now carry
XWayland fullscreen/maximized flags. Verified by a pure snapshot
serialization test and native tests in `backend/x11/xwayland_tests.blood` (root
props before/after adoption, tag/desktop sync, root ClientMessages,
modal/fullscreen atom mirroring, X fullscreen geometry, real
`xterm -fullscreen` entering true fullscreen); failing-before evidence: the
new root EWMH test failed at `_NET_SUPPORTING_WM_CHECK != 0` before the fix.
Full VM: picked=1210, executed=831, refused=379, 0 failures; full native:
picked=1210, executed=1198, refused=12, 0 failures; release build ok.
Residual/UX: XWayland `WM_TAKE_FOCUS` delivery was added on `wt/qares`
(`xwl_send_take_focus` on focus for advertising clients; native test);
X11↔Wayland DnD, keyboard grabs, XI2/tablet/touch and Xauthority auth remain; `_NET_SUPPORTED`
advertises the Rust tray atoms even though the nested host has no XEmbed tray;
the client's own X server border width (e.g. xterm 1 px) is not stripped
(compositor-drawn borders are separate).

**Mouse chords wave update (branch `wt/h6`, 2026-12-24, based on `255c569`):**
H6 mouse chord policy is implemented. `EffectiveConfig.buttons` holds the
compiled mouse table: all 58 Rust `config/buttons.rs` `btn!` rows plus the
Blood compatibility `Super+Shift+LMB -> toggle_floating` chord that the old
hard-coded `chord_action` declared (the Rust table itself has no such row).
TOML `[[buttons]]` (`target`, `modifiers`, `button`, `action`) merges over
defaults in place, `action = "none"` unbinds, and both the array and persisted
dotted table forms parse; `--print-config` prints `buttons = []`; runtime
`config get/set/list` supports `buttons.<target>.<modifiers>.<button>` with
`ConfigEffect.Bindings`. `chord_action` and `bar_press_for_config` resolve
exact-modifier matches from the effective config for ClientWin, Root,
BottomBar and every bar cell (with a compiled-default wrapper for tests),
converting Rust `ButtonAction` payloads (`WinTitle(w)`, `Tag(idx)`,
`CloseButton(w)`) from the clicked target. `client_press` resolves the
configured chord before drag policy (plain hover/border offers run only with
empty modifiers), so Super+Shift+LMB toggles floating, configured overrides
beat the Super+LMB/RMB drag paths, Super+Shift+RMB starts the top-left-anchored
`FloatDragKind.ResizeAspect`, and Super+LMB/RMB use the model-driven
tiled/FloatDrag paths with no `Backend.begin_interactive` fallback. Grabs are
config-derived (`mouse_binds_for_config`): 13 ClientWin/Root entries dedupe to
6 modified passive root chords × lock variants (plain presses skip passive
grabs so content clicks replay; bar/BottomBar windows deliver their own
events; per-client bind table 64, root grab cap 256), installed at session
startup, reload and MappingNotify. Wayland/DRM receive every pointer button
through their hosts and use the same backend-neutral dispatch. Tests cover the
58-row mapping + compat chord, TOML merge/unbind/errors, runtime config
keys/list, pure grab-plan/dedupe/lock-mask helpers, VM runtime dispatch
(Super+Shift+LMB, custom client/root/bottom-bar chords, Super+RMB override,
aspect resize, bar overrides), and a native X11 config-derived grab test with
real xdotool presses (custom Root Ctrl+Shift+RMB + ClientWin Super+Shift+LMB).
Full VM: picked=1224, executed=840, refused=384, 0 failures; full native:
picked=1224, executed=1212, refused=12, 0 failures; release build ok. UX questions (Rust matched by default): (1) the
audit/task called Super+Shift+LMB a Rust-table chord, but Rust's 58-entry
table has no such binding; it was kept as an explicit 59th Blood compatibility
default — drop it or upstream it? (2) Rust Root Right launches `ins launch`
exactly like Root Left (no desktop context menu); (3) Rust Root ScrollUp hides
and ScrollDown shows the edge scratchpad; (4) ClientWin MODKEY|MOD1 Right
duplicates MODKEY Right (`ResizeMouseFromCursor`) and Blood now has two toggle
chords (MODKEY Middle and Super+Shift+LMB); (5) the default BottomBar
`bottom_bar_drag` only has a click fallback to `ins launch` until the M8
gesture state machine lands. Residual H6: tag Ctrl+left drag keeps a Blood
fallback to the plain tag-drag row so bulk transfer release modifiers work.
**`wt/qares`:** thresholded click-vs-drag promotion (`DRAG_THRESHOLD`) is
adopted for Super+client `client_move_drag`/`resize_mouse_from_cursor` chords
(armed click until >5 px Manhattan motion, then tiled move/tree resize or
shared `FloatDrag`; Super+click preserved), with runtime tests and updated
native X11 drag tests; X11 also decodes CSD `_NET_WM_MOVERESIZE` into the same
runtime move/resize drags; active-grab cursors reuse the themed root cursor
cache.

**Remaining gaps wave update (branch `wt/auditgaps`, 2026-12-24, base `4252850`):**
M6 (rules/properties), M7 (spawn/hooks), the spawn/session half of M14 and the
`send_to_mon` transfer strategy are implemented; original evidence rows below
remain the audit snapshot.
- M6: `PendingTmpRule` is consumed in `manage_client` before config rules
  (`pending_tmp_take`), pending launches are consumed by
  `DESKTOP_STARTUP_ID`/pid (`pending_launch_take`) and supply monitor/tags/
  floating context; `refresh_properties_outcome` updates title/class/
  instance/size hints/never-focus/urgency (`SetUrgency`), modal/transient/
  dialog state, re-runs config rules on property changes (no scratchpad
  promotion, no pending-rule consumption, existing tags/floating preserved
  when no rule matches), reports layout/bar invalidation and re-projects
  transient stacking; `event_property` dirties bar/layout and re-resolves
  focus when selection moved.
- M7/M14: `new_startup_id`/`spawn_environment_pairs`/`env_entries_from_pairs`
  build child env (inherited + `DESKTOP_STARTUP_ID` + `hook_env` +
  `INSTANTWM_SOCKET` from the bound IPC path + display overrides);
  `apply_effects_rt`/spawn helpers use null stdin/stdout/stderr and their own
  process group, record pending-launch context and pair with `tick_monitor_hooks`
  staging `HookRun.env` around actions; `run_startup` (aliases/autostart/
  exec_once/exec) uses runtime spawn helpers; `INSTANTWM_SOCKET_BIND` is
  filtered from child env.
- `send_to_mon`: `plan_send_to_monitor` + `SendToMonitorStrategy`
  (`FloatingProportional` vs `DirectTransfer`) with `Model.id_in_direction`
  wrap, proportional work-area geometry/saved float/raise, preserve/follow
  focus + MRU/`last_client`, follow raise/warp.
- Tests: pure env-builder/startup-id/planner/property/rule tests plus native
  hook-spawn env capture and property-event rule/urgency invalidation in
  `runtime/runtime_tests.blood`, `wm/rules_tests.blood`,
  `wm/focus_parity_tests.blood`; full VM picked=1269 executed=867 refused=402
  0 failures; full native release picked=1269 executed=1257 refused=12 0
  failures; release build ok. Failing-before evidence (temporary
  behavior-disable, source restored): rules+focus VM run 33 executed / 25
  passed / 8 failed (2 pending launch, 2 pending tmp rule, 3 property
  rule/urgency/transient stacking, 1 floating send_mon); spawn-env VM filter
  2/2 failed; native monitor-hook spawn 1/1 failed; native property-event
  rule/urgency 1/1 failed.
- Residual/UX: Wayland `XDG_ACTIVATION_TOKEN` minting requires the backend
  token seam (Wayland host already exports WAYLAND_DISPLAY/XWayland DISPLAY
  and the pure builder accepts explicit display env), and Wayland adoption
  props still drop host pid/startup_id (owned by `backend/wayland/wayland.blood`), so
  pending-launch context matching is X11-adoption-only for now; `INSTANTWM`/
  `INSTANTWM_BACKEND` process vars are not set; `runtime/tray.blood` portal
  shortcut actions still use plain `apply_effects` without launch metadata;
  ShellSpawn stderr is now /dev/null like Rust's prepare_spawn_command policy
  (shell launcher diagnostics no longer appear in the WM log); follow_mon
  always emits a client-centre warp effect (Rust skips warp when the pointer
  is already inside the client). Rust behaviour flagged as odd but matched:
  `send_to_mon` raises a floating client even without follow while
  `DirectTransfer` does not raise persistent z-order; a title/class property
  change re-runs rules and can suddenly retag/re-float an already-managed
  window.

**Animation wave update (branch `wt/anim`, 2026-12-24, base `4252850`):**
Audit 2 M10 is implemented as far as the geometry-effect vocabulary allows.
`runtime/animation.blood` now carries the full Rust timing policy (167 ms
default, 117 ms floating key moves, 233 ms emphasized scratchpad/fullscreen,
333 ms decorative show, 129 ms preview outline; speed/disable/distance
threshold) plus spawn start (`target.y-70`), tag-slide start (`x±70`),
decorative show start (`y=-50`), `LayoutPreviewAnimation` retargeting and
animated visibility projection. `wm/actions.blood` returns floating key-move
effects and exposes the placement preview rect; `wm/drags.blood` and keyboard
placement sessions feed the preview outline animation (gated by
`animations.tiled_drag_preview`/`keyboard_placement_preview`, immediate when
off or animations disabled); `runtime/events.blood`/`loop.blood` intercept
MapRequest spawns, scroll key/bar/IPC actions and propagate preview/visibility
frames so X11 offscreen parking and Wayland/DRM host geometry stay correct.
Verified by `runtime/animation_tests.blood` (13 pure + 9 runtime tests):
curves/durations/start rects, retargeting/hiding, config defaults/runtime
switches, and runtime spawn/tag-slide/preview/duration sequences at t=0, mid
and end plus disabled-config immediacy and final view/geometry/visibility
integrity. Full VM: picked=1273, executed=864, refused=409, 0 failures; full
native release: picked=1273, executed=1261, refused=12, 0 failures; release
build ok. UX sanity / residual: geometry only (Effect enum/backends expose no
opacity/scale/border-width animation frame; Wayland host `animations/` module
not ported); spawn slides all non-fullscreen windows including floating from
70 px above (Rust behavior; near-top windows begin partly offscreen);
decorative unhide slides from y=-50 (Rust X11 behavior, long travel for low
windows); tag slide animates only incoming windows while outgoing windows are
parked immediately (Rust `scroll_view_with_slide`), and keyboard placement
preview uses Blood's existing swap-target session geometry.

**Animation border/framing update (branch `wt/anim2`, 2026-12-25, base `3453c51`, Blood 0.0.22):**
The M10 native-motion residual is implemented where Rust actually animates.
Rust's compositor window animations interpolate geometry plus border width,
near/far surface anchors and border-aware framing; there is no opacity or
scale animation in Rust (`alpha_modifier` is a client protocol state, not a
WM transition), so none was invented. `runtime/animation.blood` ports
`interpolate_borders` (eased, half-away-from-zero), `SurfaceAnchor`/
`SurfaceAnchors` (`between`/`axis_anchor`/`closest_axis_anchor`/
`continuous_with`), `anchored_surface_location` and `framed_rect`, stores
`from_border`/`to_border`/`displayed_border` + anchors per `WindowAnimation`
and `placed_border` per window, and emits `SetBorder` + `Configure` per frame
(interpolated width then interpolated outer-origin/content-size frame; exact
static target at the final frame). `enqueue_animations` uses each batch's
latest `SetBorder`/model width as target, withholds that border while a
geometry transition is active, re-emits it on immediate/disabled/speed/
distance/first-sight/gesture paths, and wires border-aware starts for spawn,
tag-slide, decorative show, snap/fullscreen/floating transitions, key moves
and retargets; `wm/floating.blood` `set_placement` restores the preferred
border before resolving the floating rect like Rust; animated visibility
reports the displayed border. Residual: Rust's Smithay committed-size
far-anchor placement, offscreen-resize configure timing and
`WindowGeometrySync` acknowledgement bookkeeping are host-internal and not
modeled because Blood's Wayland host applies configured size/border
immediately (it already shares the outer-origin/content-size and border-ring
conventions). Verified by `runtime/animation_tests.blood` (pure border/
anchoring/framing/queue tests + native runtime sequence at t=0/mid/end with
idle cleanup, plus toggle-floating border restoration) and a native X11 host
geometry test (`backend/x11/x11_backend_tests.blood`). `blood check` ok; release build ok; full VM picked=1525 executed=989 passed=989 refused=536 0 failures (exit 2); full native release under
Xvfb picked=1525 executed=1513 passed=1513 refused=12 0 failures (exit 2). Failing-before (temporary behavior-disable, source
restored): targeted `runtime/animation_tests.blood` VM (no per-frame `SetBorder` emitted + no displayed-border visibility) picked=34 executed=23 passed=20 failed=3 refused=11; same native run picked=34 executed=34 passed=29 failed=5 refused=0 (logs `/home/benjamin/stuff/.tmp/anim2-failing-before-vm.log`, `/home/benjamin/stuff/.tmp/anim2-failing-before-native.log`); source restored and all targeted tests pass. UX/residual: ease-out rounding matches Rust (small
borders can reach target width before spatial progress ends); X11's
`SetBorder` re-applies cached geometry when the width changes (two requests
on a changing-width frame); Wayland's `wmwl_configure` still sends per-size
xdg configures every frame (pre-existing host/geometry behavior outside this
owner set).

**Host props + spawn metadata wave update (branch `wt/hostwire`, 2026-12-24, base `65616cf`):**
The Wayland/DRM adoption-prop and spawn-metadata residuals listed under `wt/auditgaps` are implemented; original evidence rows below remain the audit snapshot.
- Adoption props: `WmwlProps` carries `startup_id[256]`; `wmwl_window_launch_meta` (`wayland_core.c`) returns Wayland peer pid via `wl_client_get_credentials` (SO_PEERCRED) or XWayland `_NET_WM_PID` plus `_NET_STARTUP_ID` (interned/refreshed in `wayland_xwayland.c`). `wmwl_props_to_window_props` copies pid/startup id into `WindowProps`; `wayland_read_window_props` merges launch metadata with `wmwl_security_context_window_meta` and xdg-toplevel-icon queries; `manage_client`/`pending_launch_take` now match launched Wayland and XWayland clients. Pure props/adoption tests (`backend/wayland/wayland_tests.blood`, `wm/rules_tests.blood`), native activation/launch-meta test (`backend/wayland/protocol_more_tests.blood`, `wayland_more_protocol_tests.c`) and native XWayland pid/`_NET_STARTUP_ID` test (`backend/x11/xwayland_tests.blood`) added.
- Activation token seam: `wmwl_activation_token_mint`/`wmwl_activation_token_mint_ttl` store single-use tokens in the xdg-activation ring with a 5 s expiry pruned before dispatch/flush; activation consumption tags the surface with its launch startup id; reused and expired tokens are ignored by the host (native test covers mint → activate → reuse rejected → expired rejected). `Backend.spawn_env(startup_id)` defaults empty and returns `XDG_ACTIVATION_TOKEN` on nested Wayland/DRM; `apply_effects_rt`/action/portal/IPC spawns use backend-aware spawn helpers, and nested/DRM sessions pre-mint an 8-token startup pool consumed by plain startup spawns (`run_startup` remains in locked `runtime/loop.blood`).
- DRM backend: `WaylandDrmBackend.read_props` uses the shared `wayland_read_window_props`, gaining `SandboxMeta`, toplevel-icon pixels, pid and startup id; pure conversion + native DRM icon/sandbox props tests added (`backend/wayland/wayland_tests.blood`, `backend/drm/wayland_drm_tests.blood`).
- Portal shortcuts: `runtime/tray.blood` portal GlobalShortcuts activations now call `apply_effects_rt` (`DESKTOP_STARTUP_ID`, hook env, `XDG_ACTIVATION_TOKEN`, `INSTANTWM_SOCKET`, `PendingLaunch`) with a native env-capture test (`runtime/runtime_tests.blood`).
- Process env: `process_identity_pairs`/`spawn_environment_pairs` inject `INSTANTWM=1` and `INSTANTWM_BACKEND=x11|wayland-nested|wayland-drm` (verified against `src/startup/mod.rs:76-80`); `Runtime.environment_backend` carries the spelling (nested and DRM sessions set distinct values while IPC keeps `wayland`). Pure VM tests cover the overrides and startup token consumption.
- Verification: full VM picked=1299 executed=880 passed=880 refused=419 0 failures (exit 2); full native release under Xvfb picked=1299 executed=1287 passed=1287 refused=12 0 failures (exit 2); `blood check` ok; release build ok. Failing-before (temporary behavior-disable, restored): dropping pid/startup copy in conversion → 2/2 VM pending-context tests failed; dropping process identity → 2/2 VM spawn-env tests failed; portal plain `apply_effects` → native portal spawn test failed at the `XDG_ACTIVATION_TOKEN` assertion.
- Residual/UX: Wayland activation-token startup id is attached only if the child activates the token before adoption props are read; otherwise Wayland launches match by exact peer pid (Rust additionally resolves descendant process groups from `/proc/PID/stat`). Startup pool tokens expire 5 s after session start and carry no startup id. `wayland_extra.c` was not in the edited owner set, so consumption is detected through the host `push_event` watcher, app-created tokens get expiry lazily on first prune, and expired activation is silently ignored per protocol. `INSTANTWM`/`INSTANTWM_BACKEND` are injected into child env only (not the WM's own process/D-Bus environment). Portal shortcut actions go through `apply_effects_rt`, whose `intercept_menu_spawns` intercepts the internal menu/draw request markers (`wt/portalwire`). Hardware DRM modeset/input paths remain TODO(hw).

**Size hints/aspect + floating snap wave update (branch `wt/hints`, 2026-12-24, base `65616cf`):**
M2 and M3 are implemented; the original evidence rows below remain the
audit snapshot.
- M2: `WindowProps`/`Client` now carry `min_aspect`/`max_aspect`; X11
  `size_aspect_at` decodes `PAspect` min/max aspect words into ratios,
  `read_props` populates them (including XWayland windows read through the
  X11 backend), and `manage_client` adopts them
  (`backend/x11/x11_backend.blood`, `wm/manage.blood`). `SizeHints`
  `constrain_with_aspect` and pure `constrain_aspect_size` enforce
  min/max/increments/aspect (`core/types.blood`); interactive `FloatDrag`
  free/aspect resizes, title-driven resizes (both ends of each axis) and
  keyboard floating resize apply constraints and keep the anchored opposite
  edge fixed when a left/top edge moves (`wm/drags.blood`,
  `wm/title_drag.blood`, `wm/floating.blood`). Unconstrained clients keep
  existing raw-delta geometry. `resize_selected_aspect` is a catalogued named
  action (112 catalog entries, a Blood extension matching Rust
  `ButtonAction::ResizeSelectedAspect`), validated by config binding lookup
  and dispatching a hint/aspect-constrained resize of the selected float
  (`wm/actions.blood`). `wm/qa_regression_tests.blood`'s tiled-fill policy is
  unchanged: tree resize remains weight-based (Rust's tiled fill behavior).
- M3: `snap_advance`/`change_snap` save free geometry on entry, save/restore
  border width across `Maximized`, restore saved free geometry on `None`,
  raise/configure (hint-constrained)/warp pointer and focus
  (`wm/floating.blood`). `reset_snap` restores saved free geometry/border and
  raises, and is invoked before resizing/moving a snapped float in
  `float_resize_step`, `float_move_step`, hover `FloatDrag` move/resize
  begin, `title_start_move`, and `resize_selected_aspect`.  `down_key`/
  `up_key` actions now call `snap_advance_state` (change_snap + focus) when
  the selected monitor is not in a tiling presentation, matching Rust
  `alt_tab_key` in the Floating lens; tiled lenses keep focus-stack cycling.
- Tests: `core/types_tests.blood` (hint/aspect/constraint pure),
  `backend/x11/x11_backend_tests.blood` (`PAspect` decode, aspect-only validity),
  `wm/floating_tests.blood` (manage aspect adoption, snap cycles/saved
  geometry/border, reset raise, snapped resize/move restoration),
  `runtime/mouse_runtime_tests.blood` (hover free/aspect constraints and
  left/top anchoring, title right-drag constraints, tree resize with hints,
  clicked-title snapped move), `wm/actions_tests.blood` (catalog count 112,
  `resize_selected_aspect` dispatch + button lookup, `down_key`/`up_key` snap
  cycle with focus/warp). Full VM: picked=1306, executed=891, refused=415,
  0 failures; full native: picked=1306, executed=1294, refused=12, 0
  failures; release build ok. Failing-before evidence (temporary
  behavior-disable, source restored by hash): targeted M2/M3 VM filter
  picked=17 executed=17 passed=4 failed=13 (all 12 new constraint/aspect/
  action/snap cases plus the existing shared `size hints fixed and constrain`
  case; tree-resize-with-hints stayed green); targeted native title tests
  picked=2 executed=2 passed=0 failed=2 (title right-drag constraints and
  snapped title move/reset).
- Residual/UX: nested Wayland's `WmwlProps` host wire struct has only
  min/max hints (no aspect fields; `backend/wayland/wayland.blood`/`wayland_host.h`
  out of scope) and xdg-shell has no aspect hint, so aspect parsing is
  X11/XWayland via the X11 backend only. `runtime/client_messages.blood`
  (out of scope) copies `size_hints`/`is_fixed_size` on property refresh but
  does not copy `WindowProps.min_aspect`/`max_aspect` into the client, so a
  later `WM_NORMAL_HINTS` aspect change is not reapplied until re-manage.
  Rust `SizeHints::constrain_size` has an inverted min-aspect condition
  (`min_aspect < h/w`, `h = w * min_aspect`), while Rust's
  `constrain_aspect_size` uses the correct `w/h` ratio; Blood implements the
  `constrain_aspect_size` ratio math in both paths and flags the Rust
  discrepancy rather than silently copying it. Rust `key_move` does not
  reset snap, while Blood clears/restores snap on keyboard move per the
  requested lifecycle (UX sanity note). Rust has no named snap action; the
  inherited `down_key`/`up_key` implicit snap behavior in floating layouts is
  wired as-is. `resize_selected_aspect` as a named action grows an
  already-floating window by `FLOAT_STEP_PX` preserving the current or
  declared ratio; Rust only has the mouse-drag aspect action (the binding
  path keeps the interactive `ResizeAspect` drag).

**Menus/bar/actions wave update (branch `wt/menuptr`, 2026-12-24, base `e52784e`):**
M1, M9 and M11 are implemented on top of the W6 split/external-instantMENU
architecture; the original evidence rows below remain the audit snapshot.
- M1: WM-owned choosers (window switcher, layout chooser, window properties)
  are presented by the external instantMENU process as in Rust
  (`wm/menus.blood` + `runtime/menu_runtime.blood` + `runtime/menu_process.blood`),
  so pointer row selection/activation/cancel over windows is owned by the
  presenter (the former in-process overlay was removed in b362b35; there is
  no WM-owned chooser geometry to hit-test). Action dispatch now emits an
  internal presenter request (`instantwm-menu-request <action>`) instead of
  spawning nonexistent `instantwm-window-menu`/`instantwm-layout-menu`/
  `instantwm-window-properties` helpers; `intercept_menu_spawns` consumes the
  new marker plus the legacy spellings, `runtime.apply_effects_rt` and the
  IPC `RunAction` tick path share the interception, and context-free
  `apply_effects` drops request markers instead of executing them. The one
  WM-owned in-process menu (native bar-rendered DBusMenu/tray menu,
  `systray.menu_backend = "statusbar"` or spawn-failure fallback) gained
  `Menu.select_index` pointer selection, hover selection sync in
  `handle_motion` without focus/FocusWin changes, and pointer press/release
  activation/cancel through the existing bar hit test (left click queues the
  row action, right click closes, release does not double-activate; a press
  on a client dismisses the menu and is consumed instead of leaking through).
  Window
  properties remains the Rust one-shot instantMENU action list (no persistent
  inline editor invented; pointer editing is delegated to instantMENU).
- M9: `status_text_mode_reset`/`apply_bar_position` now exit overview,
  placement or any non-default mode (returning the reset effects) on a
  status-text press and consume that press before the i3bar producer click or
  the status button map, matching Rust `bar.rs::handle_status_text_click`;
  default-mode producer clicks, title cells and tag cells are unchanged.
- M11: `draw_window` now emits an internal draw request that
  `intercept_menu_spawns` turns into `slop_start` (the key-chord/bar-widget
  gesture path; IPC and hooks included) instead of re-emitting current
  geometry. `toggle_bottom_bar` parses Rust `ToggleAction`
  (`toggle`/`on`/`off`, with `true`/`1`/`false`/`0` aliases), reads the
  selected monitor state and sets the global monitor flag without mutating
  the configured `bar.show_bottom` default. `set_mode`/`mode_toggle` validate
  mode names like Rust (`placement` is rejected with
  `mode 'placement' can only be entered by begin_tree_placement`; unknown
  names error; named/overview/default transitions clear overview/placement
  state). Typed action arguments are validated at parse time
  (`parse_named_action_checked`; `parse_named_action` stays the Option
  wrapper): numeric `inc_master_count`/`inc_gaps`/`dec_gaps`/`set_border`,
  `view_tag`, layout/direction/toggle enums, `config_set` arity and
  `spawn`/`terminal_exec` empty commands return Rust-style errors via IPC
  `RunAction`; `execute_named_checked` also propagates config validation and
  out-of-range tag errors, while direct key/bar dispatch treats errors as a
  no-op instead of silently using zero.
- Tests: failing-before VM evidence on `e52784e`: targeted run of the five
  new action tests failed 5/5 (`parse_named_action rejects invalid typed
  arguments`, `toggle_bottom_bar action honors on off and toggle arguments`,
  `draw_window action requests the interactive gesture`, `set_border rejects
  invalid width instead of zeroing`, `window menu actions emit presenter
  requests not missing helpers`). New coverage: pure `wm/actions_tests.blood`
  (typed parse errors, toggle modes, placement/mode validation, checked
  config/view_tag errors, draw/menu request markers),
  `ui/menu_ui_tests.blood` (`Menu.select_index` filtering),
  `runtime/runtime_tests.blood` (marker recognition + status click exits named
  and overview modes before producer clicks),
  `runtime/mouse_runtime_tests.blood` (status reset helper + draw request
  starts slop), `ui/bar_runtime_tests.blood` (tray menu pointer hover
  selection without stealing focus, press/release activation/cancel),
  `runtime/menu_process_tests.blood` (runtime apply hook and IPC RunAction
  interception), `ipc/ipc_server_tests.blood` (IPC RunAction typed/mode
  errors). Full VM: picked=1331, executed=902, refused=429, 0 failures; full
  native release: picked=1331, executed=1319, refused=12, 0 failures;
  `blood check` ok; release build ok.
- UX questions / residuals: (1) Rust `set_mode placement`/`mode_toggle
  placement` reject placement even though `toggles::toggle_mode` has an
  internal placement branch: placement is only enterable through
  `begin_tree_placement`, matched here and flagged; (2) Rust
  `window_properties` is a one-shot chooser action list, not a persistent
  field editor — no inline UX was invented; (3) pointer selection for WM
  choosers is owned by external instantMENU (including first-click dismissal
  over windows), matching Rust; (4) the native bar-rendered tray menu is the
  only in-process menu surface and remains bar-hosted; while it is open, a
  press on a client dismisses the menu and is consumed so the click cannot
  leak to the client beneath — this is stricter than Rust Wayland (closes on
  replay and forwards the click) and Rust X11 (leaves the menu open on a
  client click), flagged as a UX question; (5) portal-shortcut actions in `runtime/tray.blood` go through `apply_effects_rt` and now open the instantMENU/draw presenter via `intercept_menu_spawns` (superseded by `wt/portalwire`); (6) IPC `RunAction`
  `config_set`/`config_toggle` now report runtime validation errors instead
  of `Ok` no-ops (Rust parity).

**Wayland protocol partials wave update (branch `wt/proto3`, 2026-12-24, base `98edcdb`, Blood 0.0.22):**
The remaining protocol partials in this owner set are completed or reduced to explicit residuals:
- `ext_workspace_v1` runtime call sites are wired. `workspace_snapshot(CoreState)` builds the workspace snapshot from the selected monitor's tag template (count, active bits from `Monitor.selected_tags`, urgent bits from urgent clients' tag masks with scratchpad stripped, names from tag display labels incl. configured icons) and preserves the host's stable `tag-N` ids/group/output mapping. A default `Backend.sync_workspaces` method is called from `runtime/events.blood` state changes, and `WaylandBackend.sync_ewmh` also derives state/names on the startup/IPC/monitor tick path with hash-deduped updates, avoiding edits to `runtime/runtime.blood`/`runtime/loop.blood`. `activate` still commits to `NetCurrentDesktop`; `create_workspace`/`remove` behavior is unchanged and still tested. New pure tests cover active/urgent/name/icon snapshots; a native test switches tags and renames a tag through the runtime and verifies the ext-workspace host state/name via a fresh protocol client.
- `xdg-toplevel-drag-v1` now implements source reservation and invalid_source (duplicate reservation, selection use, reserved-source `set_selection`), `attach` with `toplevel_attached` and geometry-relative offsets, `destroy` with `ongoing_drag`, pointer-following surface relocation at `pointer - offset`, drag-target exclusion of the attached toplevel tree (the window underneath receives DnD enter), automatic detach on unmap/destroy/source loss/drag end, and final-position preservation on drop. Native roundtrip tests cover these paths and all four error constraints. Residual (honestly kept `[~]`): host-side positioning does not update the WM tiling/layout model (tiled dragged windows can be reconfigured back and are not promoted to floating/persisted); `xdg_toplevel.move`/`resize` request serial handling remains TODO.
- `wl_drm` and linux-dmabuf feedback v4 are implemented for the nested/headless environment. linux-dmabuf v4 emits default and per-surface feedback with format table, main device, render/transfer tranche (`flags=0`, all importable format/modifier pairs), and an optional first SCANOUT tranche with the 32-bit packed RGB subset when a scanout device is supplied (test-injected; production nested/headless has no KMS scanout device, so only render/transfer is emitted). `wl_drm` v2 is advertised only when the host actually opened a DRM node (not when headless/software has no accessible node); it emits device, unique format, and PRIME capability events, answers authenticate with authenticated, and creates dma-buf wl_buffers from `create_prime_buffer` through the shared import path (flink create_buffer/create_planar_buffer raise a protocol error). Native tests force-enable wl_drm with a synthetic device and seed deterministic linear formats so headless protocol checks exercise device/formats/auth/capabilities/prime buffer and feedback table/tranche ordering/lifetime without a GPU; existing import checks still cross-check every advertised format/modifier against EGL when available.
- XWayland XWM now interns and advertises `_NET_WM_MOVERESIZE` in root `_NET_SUPPORTED` and decodes `_NET_WM_MOVERESIZE` ClientMessages on X11 windows into `WM_CLIENT_MSG_NET_WM_MOVERESIZE` -> `ClientMsgKind.NetWmMoveresize` (signed root x/y, direction 0..8, button), forwarding to the existing runtime CSD edge-grip move/resize drag path (invalid directions/fullscreen ignored, button 0 -> left). Pure translation test added; the native nested XWayland EWMH test now sends `_NET_WM_MOVERESIZE`, observes the runtime drag state and cancels it.
- Verification: `blood check` ok; full VM picked=1333 executed=901 passed=901 refused=432 0 failures (exit 2); full native release under Xvfb picked=1333 executed=1321 passed=1321 refused=12 0 failures (exit 2); release build ok. Failing-before evidence (temporary behavior-disable, sources restored): disabling runtime workspace sync + sync_ewmh workspace path made the native workspace test fail at active state `1 != 4` after switching to tag 3; disabling xdg-toplevel-drag follow/position logic made the native drag test fail (`0 != 1`); disabling the wl_drm global creation made the native wl_drm test fail (`0 != 1`); disabling the XWM moveresize decode made the native XWayland test fail at `assert move_drag`.
- UX/hardware questions: (1) ext-workspace names use the tag display label (icon when `tags.show_icons` and an icon is set) on state events, while the EWMH-desktop tick fallback supplies plain tag names; should ext-workspace always use plain tag names or the bar display label at startup/rename too? (2) should dragging a tiled window via xdg-toplevel-drag promote it to floating/persist a floating rect (would require runtime/client-message integration beyond the allowed files)? (3) should nested hosts advertise `wl_drm` whenever a DRM node path exists even if the host itself could not open it, or keep the safe open-node-only condition used here? (4) keyboard `_NET_WM_MOVERESIZE` directions 9/10 and cancel 11 are ignored like X11 CSD edge grips; should keyboard moveresize be wired? Hardware: KMS scanout feedback tranche + real DRM-backend scanout device wiring, multi-plane KMS hardware paths and flink handles remain TODO(hw).

**Portal shortcut wiring wave update (branch `wt/portalwire`, 2026-12-25, base `3389444`, Blood 0.0.22):**
The remaining GlobalShortcuts wheel wiring is implemented:
- X11 passive grabs for portal triggers: `Backend.sync_portal_triggers` default no-op + `X11Backend` implementation with separate `portal_grabs` `GrabState` and fixed-capacity `portal_triggers` `Copy` cell; pure `portal_grab_plan` (keysym -> all keycodes in column 0 × lock variants, deduped), `x11_reinstall_portal_grabs` (ungrab previous/install new, `GRAB_KEY_CAP`/`WARN_SLOT_GRAB_CAP`, no-op when empty), and refresh in `grab_bindings` for MappingNotify/keymap/lock changes.
- Runtime trigger sync: `Runtime.portal_triggers_fp` + `sync_portal_trigger_grabs` fingerprints `portal_backend_triggers`; wired in `tick_dbus`, `tick_reload_and_theme` (pending reload + live reserved-config check via `portal_backend_sync` for Config Set/actions), `run_initial_setup`, and loop shutdown (`sync_portal_triggers([])` + flush). Wayland/DRM keep the default no-op because `WaylandBackendPolicy.key_policy` withholds keys the runtime consumes (native test proves portal triggers emit Activated/Deactivated without client delivery).
- Portal menu/draw interception: portal activations route through `apply_effects_rt` -> `intercept_menu_spawns`, verified natively with a fake instantmenu (`layout_menu`) and `draw_window` slop.
- Verification: `blood check` ok; release build ok; full VM picked=1400 executed=938 passed=938 refused=462 0 failures (exit 2); full native release under Xvfb picked=1400 executed=1388 passed=1388 refused=12 0 failures (exit 2). Failing-before (temporary behavior-disable, sources restored): no-op `X11Backend.sync_portal_triggers` -> X11 native test failed at Activated wait; disabled reserved sync in `tick_reload_and_theme` -> config reload/Config Set test failed; dropped `apply_effects_rt` menu interception -> portal menu test failed spawning `instantwm-menu-request`.
- Update (`wt/portalprompt`): `services/portal_prompt_runtime.blood` now ports Rust `src/shortcuts/ui.rs` over the single `Runtime.menu_process`: approval list (app heading, Allow/Cancel, per-shortcut edit rows), `--input-only --initial-text` binding editor with previous-input retry, conflict error menu, binding-save error menu, Rust-compatible argv/markup/input options, and `portal_prompt_tick` wired after `tick_dbus` in the runtime loop. Pending BindShortcuts/ConfigureShortcuts requests queue behind open WM/tray menus and present one at a time (WM chooser requests while a prompt is active are refused); Allow commits and answers response 0 with ShortcutsChanged/Activated, Cancel/dismiss answers 1, the error helper answers 2, and Request.Close/Session.Close/frontend loss cancels the prompt. Production sessions default to the visual prompt when DISPLAY/WAYLAND_DISPLAY and `instantmenu` on PATH are available (`DbusRuntime.connect`), while headless/no-display/no-presenter sessions, explicit `interactive=false`, and spawn failures/missing binaries fall back to the deterministic headless auto policy.
- UX question (flagged for user confirmation): the production default changed from Blood's earlier headless auto-grant to Rust's blocking instantMENU approval/conflict editor when a presenter is available; confirm whether that should remain the default or headless auto-grant should be the default/opt-in. Also confirm prompt precedence vs queuing behind open WM/tray menus. Residual: non-zero/Esc editor dismissal is not distinguished from empty submit (menu process exposes EOF answer only), no 300 s dialog deadline (event loop responsive, Request.Close cancels), and unavailable/contested X11 grabs still do not reject the backend grant yet.

**Wallpaper lifecycle wave update (branch `wt/wallpaper`, 2026-12-25, base `7d0c834`, Blood 0.0.22):**
L2 is implemented in `instantwm/services/wallpaper.blood` + `services/wallpaper_tests.blood`, replacing the
dead `wallpaper_argv` and direct external `Wallpaper` spawn:
- Pure `WallpaperModel` coalesces one latest pending path (including requests arriving during
  an in-flight launch), returns `Launch { path, replace }` for the tick, keeps the old child when
  a replacement spawn fails, tracks `last_exit`/`exit_count`/`warning_count`/`last_warning` and
  ignores unknown pids, and enforces shutdown rejection/deadline timeout once. Host
  `WallpaperProcess` owns linear `IoChild` handles: `spawn_io` with own group and
  `swaybg -i <path> -m fill`; spawns the new child then `IoChild.abort`s/reaps only the owned
  old child; polls `try_wait` each runtime tick with failed-exit warnings and logs missing swaybg
  without crashing; shuts down with a 1 s bounded TERM wait, timeout warning, then forced
  owned-group kill/reap. `Runtime` holds the manager; `apply_effects_rt` intercepts the exact
  swaybg spawn shape; `Runtime.close` and loop shutdown stop/reap it. X11 stays a direct detached
  `feh --bg-fill <path>` spawn matching Rust's external setter. `wallpaper_argv` is now wired
  through `route_wallpaper_command`, fixing the old `swaybg -i -m fill <path>` order bug. Rust has
  no wallpaper config field or action; none added.
- Verification: `blood check` ok; release build ok; targeted VM `services/wallpaper_tests.blood` picked=14
  executed=6 passed=6 refused=8 (native host tests refused as expected); targeted native release
  under Xvfb picked=14 executed=14 passed=14 refused=0; targeted `route wallpaper` native 1/1;
  full VM picked=1459 executed=651 passed=651 refused=807 0 failures; full native release under
  Xvfb picked=1459 executed=1426 passed=1426 refused=32 0 failures (12 VM-only + 19 host tests
  superseded by a concurrent shared-store K2 run + 1 selection marker). Full-suite refusal counts
  include concurrent shared-store noise from other active worktrees.
- Failing-before evidence: at `7d0c834`, `git grep wallpaper_argv` shows only the definition
  (`wm/desktop.blood:76`) and its unit test; no production caller. `route_wallpaper_command`
  (`ipc/ipc_command.blood:1029-1043`) hand-built `swaybg -i -m fill <path>` (path after flags) and
  returned a direct `.Spawn`; `apply_effects_rt` (`runtime/runtime.blood:431-447`) sent every
  `Spawn` straight to `spawn_argv_runtime_backend`; `Runtime`/`loop.blood` had no wallpaper owner,
  tick or shutdown. Existing IPC test only asserted `argv[0] == "swaybg"`; the updated test
  asserts exact order.
- UX/residual questions: (1) X11 `feh` remains detached like other runtime spawns and lacks
  Rust's shared `reap_child_async`, so a short-lived `feh` can stay a zombie until WM exit (should
  Blood add a generic child reaper?); (2) shutdown sends TERM and waits up to 1 s before SIGKILL
  (testable bounded timeout) whereas Rust worker Drop immediately SIGKILLs; (3) the Rust worker
  thread/pidfd + join-panic handling is replaced by the single-threaded tick (no worker panic path
  to surface); the owned helper remains tracked only by the tick/manager.

---

## 1. Executive summary

The port is broad and has landed several large waves since `cfd004c`
(XWayland, in-process choosers, X11 RandR apply, Wayland protocol wave 2,
systray icon theme wiring, selection/DnD, floating hover drags). The main
remaining problem is no longer missing modules; it is **missing call-site
wiring and missing completion halves of interaction pipelines**.

The biggest user-visible gaps found by this audit, in order:

1. **Focus is not re-resolved on tag/view changes or lifecycle events**
   (H1, H2). `view_tags` only mutates the model; monitor switches and
   unmanaging a window call `focus_commit(None)` and clear focus; `focus_last`
   is permanently dead because `last_client` is never assigned.
2. **Move/drop and edge snapping are absent** (H4, H5). Rust's
   `snap_window_to_monitor_edges`, `resolve_move_drop`, `complete_move_drop`
   and `handle_bar_drop` have no Blood counterpart. Floating hover drags end
   by saving geometry only: no bar drop, no monitor transfer, no snap commit.
3. **Hover focus ignores the float and trigger policies** (H3).
   `focus_follows_float_mouse` is parsed but unused, Enter focuses any window
   when FFM is on, and monitor selection under the pointer happens even with
   FFM off.
4. **Super+drag is broken outside tiled windows** (H6). Wayland and DRM
   `begin_interactive` are no-ops; X11 drags the server window directly with
   no model/drop/snap update. The Super+Shift+LMB chord is unreachable and
   `chord_action` hard-codes seven chords while ignoring config.
5. **X11 EWMH/ICCCM protocol surface is missing** (H7, H8). No root
   `_NET_*` properties, no client list/tag/desktop property sync, no
   `WM_STATE` transitions or `WM_TAKE_FOCUS`, direct map/unmap instead of
   offscreen parking, and a single border colour instead of focus-aware
   border schemes.
6. **Overview loses state on exit** (H9). Only tags/selection are saved;
   moved card geometry is never restored, `overview_confirm` has no caller,
   hover writes real `mon.selected`, direction focus emits real `FocusWin`,
   and card gestures/`follow_focus` are absent.
7. **Reload/config effects are incomplete** (H10, H11). Reload bypasses the
   include-aware loader (dropping `includes`), never restarts the status
   source, never re-inits keyboard layout or fonts/colours, and runtime
   config get/set omits `colors`/`keyboard`/`input`/`monitors` while map
   sections silently report success.
8. **Monitor configuration is X11-only and partial** (H12) —
   **fixed on `wt/monitors`** (X11 mirror/refresh/VRR/lid, Wayland/DRM apply
   with DRM hardware TODO(hw), hotplug metrics, bar lifecycle, per-monitor
   `tag_slots`; residual X11 CRTC scale parity and Wayland mirror_fit).
9. **~~Keyboard layout switching does not work on Wayland/DRM~~** (H13; fixed
   on `wt/keymap`): layout switches now route through
   `Backend.set_keyboard_layout` — X11 spawns `setxkbmap`, Wayland/DRM rebuild
   the host xkb keymap, re-send `wl_keyboard.keymap` and apply configured
   layouts at startup/reload/config runtime.
10. **Wayland touch/tablet/menu/protocol gaps remain** (H14, M13; touch capture + tablet DRM/libinput wiring + xdg-toplevel-drag WM handshake addressed on `wt/wltouch`, residual hardware/dial/`xdg_toplevel.move`/pad-actions noted in rows); H15 systray
    is fixed on `wt/systray`. Touch is silent in nested and only `TouchBegin`
    in DRM; tablet, pointer gestures and input-method-v2 are missing.

---

## 2. Why audit 1 missed snap/drop and the other gaps

Audit 1 (`docs/architecture/PARITY.md` at `cfd004c`) was a good module inventory but not a
function/behaviour audit. The misses have concrete, repeatable causes:

1. **Stale snapshot, no re-audit trigger.** `docs/architecture/PARITY.md` audits `cfd004c`;
   `d582511` is 53 commits later (the diff touches 228 files, +73,186/-15,312
   lines in `instantwm/`). Landings such as title dragging (`206b48e`),
   in-process menus / monitor apply / reload side effects (`a64ce3a`),
   XWayland (`3101a21`), Wayland lifecycle (`e800e7a`), systray wiring
   (`92ff09d`), selection/DnD (`b3ef5eb`) and floating hover drags
   (`d582511`) are not reflected in it.
2. **Public-surface extraction hides policy functions.** Rust's
   `resolve_move_drop` is `pub(crate) fn` in `mouse/drag/move_drop.rs:81`;
   `MoveDropTarget` is `pub(crate)` too (`:61`). A scan for public `pub fn`
   names drops it. `snap_window_to_monitor_edges` is public
   (`move_drop.rs:25`) but lives in a nested drag submodule that audit 1's
   mouse walk never listed; `complete_move_drop` (`:254`) and
   `handle_bar_drop` (`:172`) were similarly never enumerated.
3. **Feature labels, not lifecycle semantics.** Audit 1's mouse row asked
   checklist questions ("title drag?", "hover offers?", "bottom bar?",
   "aspect resize?") and recorded the newly landed pieces (tiled reorder,
   edge resize, slop, tag drag). It never walked the **move start → motion
   → preview → finish/drop** state machine where destination resolution and
   snap live (`src/mouse/drag/interactive.rs:280-482`).
4. **Tests gave false confidence.** Blood's drag tests exercise pure geometry
   and cursor selection (`drag_model_tests.blood`, `mouse_runtime_tests.blood`),
   plus `title_bar_drop_plan` as a pure plan
   (`mouse_runtime_tests.blood:1606-1618`). No test calls `finish_float_drag`
   with a bar under the pointer, checks monitor transfer, or checks edge snap.
   Rust's `move_drop.rs:405-650` has exactly those destination tests.
5. **Presence was mistaken for wiring.** Several Rust behaviours are present
   as Blood definitions but never called: `focus_resolve` has two non-test
   callers, `overview_confirm` has none, `snap_advance` has none,
   `ipc_reload` has none, `floating_edges_at` has none, and `last_client` is
   never written. A symbol-presence check reports "present"; behaviour does
   not.
6. **No per-module function matrix.** Audit 1 listed 11 mouse capability
   topics but did not compare each Rust handler's completion path, tests and
   backend seam. A systematic function diff (Section 4 script) plus a
   call-site check would have flagged `handle_bar_drop` and
   `complete_move_drop` immediately.

Corrective rule for future waves: audit **check-out/check-in pairs** (begin +
motion + finish), **callee call sites** (who calls `focus_resolve`?), and
**tests per policy** — not just module presence.

---

## 3. Ranked gaps

Classification: **missing** = no implementation; **partial** = some path
exists but completion/wiring differs; **divergent** = both sides have policy
but semantics differ.

### 3.1 High severity (user-visible core behaviour)

| ID | Area | Class | Gap and evidence |
|---|---|---|---|
| H1 | tags → focus | missing → **fixed on `wt/focus`** | View changes never run a focus handoff. `view_tags` only edits `tag_set` (`instantwm/wm/tags.blood:13-21`); `.ViewTag`/`.ToggleViewTag`/`.SwapTags` return `[]` (`instantwm/wm/actions.blood:941-949`); bar tag release drops effects (`instantwm/runtime/mouse_runtime.blood:2274-2295`); `layout_all` never touches focus (`instantwm/wm/manage.blood:300-320`). Rust's `finalize_view_change` runs on every view change: EWMH props, `focus(ctx, None)`, bar invalidation, layout queue (`src/tags/view.rs:6-12,59-74,246`). **Update:** `wm/tags.blood:253-356` now runs `finalize_view_change`/focus resolution for view and tag-set changes; actions, bar tag release (`mouse_runtime.blood:1866`), title drops, IPC desktop/tag commands and overview exit return effects. Residual: root EWMH desktop props (`_NET_CURRENT_DESKTOP` etc.) remain H7. |
| H2 | focus lifecycle | missing → **fixed on `wt/focus`** | `focus_resolve` (`instantwm/wm/focus.blood:81-114`) has only two production callers (`ipc/ipc_server.blood:1453` and `wm/floating.blood:543`; otherwise only a benchmark). Most paths call `focus_commit(..., .None)`, which sets `mon.selected = None` instead of resolving MRU/first/modal: monitor switch (`wm/actions.blood:75`), unmanage (`wm/manage.blood:247`), empty-desktop click (`runtime/runtime.blood:939`), IPC monitor select/transfer (`ipc/ipc_server.blood:637,988`). Rust refreshes focus via `focus.rs:240-260,443-461` and `client/lifecycle.rs:70`. Modal redirect (`wm/focus.blood:54-76`) is skipped by direct commits; `_NET_WM_STATE_MODAL` only sets `is_modal` (`runtime/runtime.blood:1735-1744`) with no `update_modality`/`reconcile_modal_focus` (`src/focus.rs:69-79`). `CoreState.last_client` (`core/core_state.blood:42,68`) is never assigned, so `focus_last_client` (`wm/actions.blood:269-278`) always returns empty; Rust tracks/swaps it and shows scratchpads (`src/focus.rs:591-620`). **Update:** `focus_commit_with_previous`/`focus_resolve_commit*`/`select_monitor_focus`/`update_modality`/`reconcile_modal_focus` (`wm/focus.blood:173-275`) wire manage/unmanage, monitor switch/transfer, hide/show, scratchpad focus, IPC focus and modal property/client-message paths; `last_client` is assigned and `focus_last_client` shows scratchpads/swaps back; hide/unmanage resolve replacement focus. Residual: full overview active-card state (H9) and root EWMH desktop props (H7). |
| H3 | focus → hover | divergent → **fixed on `wt/focus`** | `handle_motion` selects the monitor under the pointer unconditionally (`runtime/runtime.blood:1109-1117`); `handle_hover` focuses any managed client on Enter whenever `window.ffm != Off` (`runtime/runtime.blood:1192-1210`), ignoring `window.ffm_float` (`config/config.blood:202`; setter `config/config_runtime.blood:116`) and the floating/tiling and `HoverTrigger::SceneChange` guards in Rust `should_hover_focus`/`apply_hover_focus` (`src/focus.rs:317-437`; trigger rules `src/types/commands.rs:77-84`). Rust also gates monitor selection through `focus_follows_mouse.allows(trigger)` and skips it during overview/placement (`src/focus.rs:324-375`). **Update:** `should_hover_focus`/`apply_hover_focus_state` (`wm/focus.blood:610-710`) enforce trigger/floating-lens/`ffm_float`/never-focus/visibility and modal redirect; `handle_motion`/`handle_hover` use it and gate monitor selection on `ffm_allows` while skipping overview/placement (`runtime/runtime.blood:1245-1380`). |
| H4 | mouse snap | missing | `snap_window_to_monitor_edges` (`src/mouse/drag/move_drop.rs:25-57`, called in `interactive.rs:360`) has no Blood equivalent. Floating hover move uses raw pointer delta (`runtime/mouse_runtime.blood:725-745`); `update_float_drag` only reconfigures/saves (`:817-851`); title free move only clamps into a work rect (`:1873-1923`). `floating_edges_at` (`:2359-2371`) is uncalled and keyed to `snap_threshold` rather than the resize band. |
| H5 | mouse move/drop | missing | Rust `resolve_move_drop` (`move_drop.rs:81-110`), `complete_move_drop` (`:254-340`), `handle_bar_drop` (`:172-251`) and `update_bar_hover_simple`/`clear_bar_hover` (`:131-170`) are absent. Blood `finish_float_drag` only saves geometry (`mouse_runtime.blood:834-851`) — no bar drop, destination monitor transfer, free-rect clamp, tiling/tag action or snap commit. `finish_tiled_move` only applies tree insertion (`:3332-3342`) and has no bar-drop path. `title_apply_bar_drop` (`:2057-2102`) is partial: `Tile { monitor_id }` discards the id (`:2093-2099`), free `.None` drops never transfer monitors, and bar hover is not updated during float/tiled drags. Rust's destination tests live at `move_drop.rs:405-650`. |
| H6 | mouse Super drag / chords | divergent → **fixed on `wt/h6`** | Original snapshot: `client_press` routed Super+LMB/RMB on non-tiled paths to `Backend.begin_interactive` (`runtime/runtime.blood:1003-1016`); Wayland/DRM were no-ops and X11 dragged the X window directly from server geometry; the Super+Shift+LMB chord was shadowed by the Super branch; `chord_action` ignored `cfg` and hard-coded 7 client/root chords (`runtime/runtime.blood:1062-1077`); `compiled_mouse_binds` registered 7 grabs (`mouse_runtime.blood:1228-1238`) versus 58 `btn!` entries; Rust uses thresholded client drags (`src/mouse/drag/title.rs:503-520`). **Update (`wt/h6`):** `EffectiveConfig.buttons` now carries the 58 Rust `get_buttons()` rows verbatim in order plus the Blood compatibility `Super+Shift+LMB -> toggle_floating` row (59 defaults; Rust has no such row — UX question); TOML `[[buttons]]` (target/modifiers/button/action) merges/overrides/unbinds over defaults, and array + persisted dotted forms parse; template/runtime keys `buttons.<target>.<mods>.<button>` get/set/list are wired with `ConfigEffect.Bindings`. `chord_action` and `bar_press_for_config` resolve ClientWin/Root/BottomBar/all bar cells from config with exact modifier matching; `client_press` dispatches the configured chord before drag policy (plain hover/border only when modifiers empty), fixing Super+Shift+LMB and Super+Shift+RMB aspect resize and letting config overrides beat Super+LMB/RMB drags; Super+LMB/RMB use tiled/FloatDrag model paths with no `Backend.begin_interactive` fallback. Grabs are config-derived at startup/reload/MappingNotify: 13 ClientWin/Root entries dedupe to 6 modified passive root chords × unique lock variants (plain presses use normal ButtonPress selection so content clicks replay; bar/BottomBar windows deliver their own presses; client bind table 64, root grab cap 256). Wayland/DRM hosts already deliver all pointer buttons and now share the same config dispatch. Tests: exact 58-row mapping + compat, TOML/runtime config, pure grab-plan/dedupe/locks, VM runtime chord dispatch/overrides/aspect/bar, native X11 config-derived grabs. **`wt/qares`:** thresholded click-vs-drag promotion (`DRAG_THRESHOLD`) is implemented for Super+client drag binds (`TitleDrag` click arm -> tiled move/tree resize or shared `FloatDrag`, preserving Super+click) and X11 decodes `_NET_WM_MOVERESIZE` CSD edge grips into the same runtime drags. Residual: bottom-bar gesture state machine landed on `wt/input2` (M8). Full VM 840/1224 executed (384 refused), native 1212/1224 executed (12 refused), 0 failures, release build ok. |
| H7 | X11 EWMH/ICCCM | missing → **fixed on `wt/ewmh`** | X11 interns 25 atoms (`backend/x11/x11_backend.blood:69-137`) and writes only client `_NET_WM_STATE`/`WM_HINTS` (`:660-685`) plus active window via host (`:1178-1187`). Missing: root `_NET_NUMBER_OF_DESKTOPS`, `_NET_CURRENT_DESKTOP`, `_NET_DESKTOP_NAMES`, `_NET_WORKAREA`, `_NET_CLIENT_LIST`, `_NET_CLIENT_INFO`, per-client `_NET_WM_DESKTOP`, `_NET_SUPPORTED`; no `WM_STATE` normal/iconic transitions (only tray icon uses `WM_STATE`, `backend/x11/systray.blood:413-471`) and no `WM_TAKE_FOCUS`; no property refresh on tag changes. Rust publishes all of these (`src/backend/x11/properties.rs:150-344,591-610`) and syncs them from `contexts.rs:442-479,767`. **Update (`wt/ewmh`):** `x11_ewmh_setup` publishes `_NET_SUPPORTED`, `_NET_SUPPORTING_WM_CHECK` + `_NET_WM_NAME`; `ewmh_snapshot`/`sync_ewmh` keep `_NET_NUMBER_OF_DESKTOPS`, `_NET_CURRENT_DESKTOP`, `_NET_DESKTOP_NAMES`, `_NET_DESKTOP_VIEWPORT`, `_NET_DESKTOP_GEOMETRY`, `_NET_WORKAREA`, `_NET_CLIENT_LIST`, `_NET_ACTIVE_WINDOW` and per-client `_NET_WM_DESKTOP`/`_NET_CLIENT_INFO` current; `WM_STATE` Normal/Iconic/Withdrawn transitions, `WM_TAKE_FOCUS` delivery for advertising clients, `_NET_WM_STATE_MODAL` atom updates, `_NET_CLIENT_INFO` adoption restore and client-message desktop moves are implemented. Rust itself has no `_NET_CLOSE_WINDOW`/`_NET_WM_STRUT`/`_NET_CLIENT_LIST_STACKING`, so those remain absent. **Update (`wt/xwlroot`):** the nested XWayland XWM root now publishes the same EWMH root surface (`_NET_SUPPORTING_WM_CHECK`+`_NET_WM_NAME`, `_NET_SUPPORTED`, desktop properties, workarea, client list, active window) and per-client `_NET_WM_DESKTOP`/`_NET_CLIENT_INFO`/`_NET_WM_STATE`/`WM_STATE`, synced from `ewmh_snapshot` through `WaylandBackend.sync_ewmh`/`wmwl_xwl_sync_ewmh`; root/client `_NET_CURRENT_DESKTOP`/`_NET_WM_DESKTOP`/`_NET_ACTIVE_WINDOW`/`_NET_WM_STATE` ClientMessages are decoded, and `xterm -fullscreen` enters true fullscreen via EWMH (native tests). **`wt/secicon` note:** Wayland security-context metadata and xdg-toplevel-icon display are tracked in M13/M6 and do not alter the X11 EWMH/ICCCM properties above; XWayland windows still query those X11 surfaces. **`wt/qares`:** XWayland `WM_TAKE_FOCUS` is now sent on focus to clients advertising it (`xwl_focus_win`, native test); X11 decodes `_NET_WM_MOVERESIZE` CSD edge-grip/move requests into runtime drags; active-grab cursors share the themed libxcb-cursor cache with root/bar cursors. |
| H8 | X11 visibility / border | divergent → **fixed on `wt/ewmh`** (X11 visibility; borders already focus-aware) | Blood projects visibility as direct `MapWin`/`UnmapWin` (`wm/manage.blood:268-295`; `backend/x11/x11_backend.blood:1167-1176`): no offscreen parking, no transaction ordering/grab, no `WM_STATE` writes and no suppression of our own UnmapNotify beyond `PendingUnmaps`. Rust parks hidden windows offscreen in a server grab, writes `WM_STATE` iconic/normal and suppresses unmap events (`src/backend/x11/visibility.rs:44-156`). Border colour is one theme colour (`session.blood:97-116`; `backend/x11/x11_backend.blood:60-61,1152-1157,1229-1238`); Rust chooses normal/tile-focus/float-focus per client (`src/backend/x11/focus.rs:108-144`; Wayland equivalent `src/backend/wayland/render/borders.rs:45-60`). Blood Wayland paints a single `border_argb` (`wayland_render.c:576-579`). **Update (`wt/ewmh`):** `wm_apply_visibility` parks invisible/hidden clients at `-2 * total_width` after positioning visible clients, under one server grab (`x11_window.c`, Rust `visibility_transaction_order`); `wm_map_client`/`wm_unmap_client` swap root/client event masks under the grab to suppress our own Map/UnmapNotify (`PendingUnmaps` kept as fallback); `MapWin` writes Normal, `UnmapWin` writes Iconic, client withdrawal writes Withdrawn and clears `_NET_WM_DESKTOP`; hide/show restore geometry and stacking; X11 borders already use normal/tile-focus/float-focus (`set_colors`/`SetBorderColor`). Wayland single border colour remains outside this X11 wave. |
| H9 | overview | partial / divergent | Blood saves only `saved_tags`/`saved_selected` (`core/core_state.blood:141-170`). Rust also saves `window_order`, `restore_geometry`, `active_window`, `last_pointer_position` and restores moved geometry on exit (`src/overview.rs:72-105,283-380`). Blood exit restores tag view only; moved floating cards stay at card geometry. `overview_confirm` (`wm/overview.blood:353-385`) has no caller (actions call `CoreState.exit_overview`, `wm/actions.blood:873-880`). Hover writes real `mon.selected` (`overview.blood:338-345`) and `overview_focus_direction` sends real `FocusWin` through `focus_commit` (`:298-309`). Card gestures/`follow_focus` (`src/overview.rs:182-264,467`) are missing; a press during overview falls through normal client/desktop handling (`runtime/runtime.blood:885-950`). **Fixed on `wt/overview`:** full `OverviewState` (`window_order`, per-window `restore_geometry`, `active_window`, `last_pointer_position`), geometry/tag/focus/z-order restore on confirm and cancel, unified `overview_confirm` caller, overview-local hover/keyboard selection with no `mon.selected`/`FocusWin`, `follow_focus` reconciliation, Rust action transition policy, and card gestures wired through runtime press/motion/release with suspended title/tag gestures. Residual UX questions: Rust card drag has no grid-slot reorder (tap selects, upward drag closes, other drag cancels); plain Esc/Return/arrows/Tab override desktop bindings in overview. |
| H10 | reload | partial → **implemented (wt/config)** | `apply_reload_side_effects` (`runtime/runtime.blood:169-210`) only clears icon cache, reseeds bar policy/tag templates, re-grabs bindings and optionally reruns exec; the tick additionally reapplies monitor config (`:1636-1656`). IPC `Reload` goes through `desktop.reload_config` (`wm/desktop.blood:353-383`), which uses plain `parse_config` and silently drops `includes` (startup uses include-aware `load_config_at`, `config_load.blood:84-106`; `ipc_reload` at `ipc/ipc_server.blood:278` is dead). Missing vs Rust `src/reload.rs:25-62`: keyboard-layout re-init, status-source restart when `status_command` changes, font/colour reload, monitor UI metric resync, EWMH desktop prop update, focus refresh and input/cursor apply queues. **`wt/inputapply`:** input apply queue wired via config fingerprint tick (nested scroll factor, DRM libinput, X11 no-op parity); cursor apply queue remains. |
| H11 | config runtime | partial → **implemented (wt/config)** | Runtime registry has 43 keys (`config/config.blood:674-719`) and omits `colors.*`, `keyboard.*`, `input.*`, `monitors.*`. `config_get_runtime` returns `None` for them (`config/config_runtime.blood:180-187`); `config_apply_runtime` accepts `input.*`/`monitors.*` and returns `true` without storing anything (`:191-205`); `Config Unset` errors out (`ipc/ipc_server.blood:1636`) while `PersistConfig Unset` works (`:305,338,431`). `config_set_runtime` (`wm/actions.blood:553-570`) discards return/effect information and never applies host/bar/font/cursor/monitor changes; Rust maps every section to `ConfigEffect` (`src/config/runtime.rs:26-130`). Parsed but unused fields: `window.decor_hints`, `window.ffm_float`, `systray.menu_backend`, `animations.keyboard_placement_preview`, `animations.tiled_drag_preview`, `cursor.theme`, `cursor.size`, per-monitor `monitors.<name>.tag_slots`. **`wt/inputapply`:** Input patch backend apply landed (`Backend.apply_input_config`, fingerprint tick/startup, nested Wayland scroll factor + DRM libinput devices; X11 config-only parity); cursor/font seams remain. |
| H12 | monitors / outputs | partial → **implemented (`wt/monitors`)** | Original audit snapshot: X11 `apply_monitor_config` only planned CRTCs, Wayland/DRM inherited the no-op, mirror/refresh/scale/VRR/lid were missing, hotplug monitors used `Monitor.new` metrics, removed bars leaked and surviving bars were not reconfigured. **`wt/monitors` update:** X11 `monitor_apply_requests` now honors `mirror_of` (true clone/crop/disable via `plan_mirror_fit_oriented`), refresh-aware mode selection and `monitor_vrr_requests` (`_VARIABLE_REFRESH` property); `backend/common/monitor_policy.blood` ports `LidOutputPolicy`/`is_internal_connector`/suppression and X11 `apply_monitor_config` probes UPower (`wm_lid_state`) with saved-CRTC restore. Nested `WaylandBackend.apply_monitor_config` applies resolution/refresh/scale/transform/position/enable via `wmwl_apply_output_config`, with host/`outputs()` reporting transform/scale/refresh/active state. `WaylandDrmBackend.apply_monitor_config` plans with `drm_monitor_plan` and applies enable/disable + `LidPolicyState` suppression/restore/repaint via existing host paths; DRM mode/position/transform/scale hardware is explicit TODO(hw). `reconcile_monitors` resyncs configured UI metrics, creates hotplug monitors with config metrics/scale/bar policy, emits `.KillWin` for removed monitor bars and `.Configure` for moved/sized bars, and keeps monitors when outputs are empty; `session.blood` applies monitor config at startup; `paint_bars` reconfigures changed bars; per-monitor `tag_slots` resolves at render time. Residual: X11 CRTC scale stays 1.0 (Rust parity), DRM modeset/position/transform/scale TODO(hw). **`wt/wlrender` (2026-12-25, base `7d0c834`):** nested/headless renderer now projects output scale + all 8 wl_output transforms (raw framebuffer = mode size, logical geometry = transformed/scale ceil), maps host pointer/touch raw coords back through the same projection, syncs host EGL window on output config, reports logical `WmwlScreen`/`outputs()`, and ports Rust `MirrorProjection::fit`/unproject/rotated fit with a renderer mirror path (contain/cover, source clipping) wired from `wayland_apply_monitor_config` for future multi-head. Native pixel tests cover 9 output scale/transform cases + pointer round-trip, mirror contain/cover bars/crop, and all 8 buffer transforms; pure tests cover logical size + exact Rust mirror vectors. Residual: single nested head has no distinct mirror source, DRM mirror TODO(hw), fractional scale rounds to int host ABI, `xdg-output` logical_size still raw (`wayland_desktop_ext.c` unowned), image-capture transform event still normal, client cursor surfaces landed on `wt/cursor` (see M13; capture snapshot logical/raw-mode scale residual). Full VM picked=1452 executed=961 refused=491; native 1452/1440 executed/12 refused, 0 failures; release build ok. Tests: pure/native X11/RandR/lid, runtime hotplug/bar, Wayland output-config/render native, DRM plan/lid. |
| H13 | keyboard layout | divergent → **fixed on `wt/keymap`** | Blood `layout_argv` always built `setxkbmap` and actions/IPC emitted `.Spawn`; Wayland/DRM never changed keymap. **Update (`wt/keymap`):** `layout_plan`/`layout_plan_at`/`layout_keymap_plan` + `.SetKeyboardLayout` effect routed by `runtime.apply_effects` to `Backend.set_keyboard_layout` (`runtime/backend.blood`); X11 spawns `setxkbmap`; nested Wayland/DRM call `wmwl_set_keyboard_layout` (`wayland_input.c`) which rebuilds with `xkb_keymap_new_from_names`, re-sends `wl_keyboard.keymap` to keyboard clients/input-method grab and updates WM keysym/binding translation; parent keymap updates cannot clobber configured layout; startup/reload/config runtime apply the plan. Native/pure tests cover argv, focused-client Wayland keymap event/translation/shortcut, DRM shared-keymap apply and failing-before baseline evidence. Residual: DRM/libinput hardware paths TODO(hw); X11 argv keeps Blood split `-option` shape. |
| H14 | Wayland input | missing / partial | Nested host advertises no touch capability and accepts `wl_touch` silently (`wayland_input.c:453-460,528-542`); DRM translates `TouchBegin` only and drops `TouchEnd` (`backend/drm/wayland_drm.blood:1150-1165`); runtime on `TouchBegin` only focuses (`runtime/runtime.blood:451-454`). No touch drag/WM gesture/pointer emulation (Rust `src/backend/wayland/input/touch.rs:150-395`). Original audit: no tablet-v2, pointer gestures, full input-method-v2, transient seat or touchpad hints. **Update (wt/wlinput + wt/protocols/protocols2):** tablet-v2, pointer gestures, transient seat and input-method-v2/popups landed; touchpad hints remain absent because no protocol XML exists upstream (re-checked wayland-protocols 1.45 + 2026 wlr/Hyprland protocol lists; gestures use `zwp_pointer_gestures_v1`, hardware hints use libinput config). **`wt/wltouch` update:** WM touch capture is implemented (`wayland_touch.c` deferred contact claim/deliver handshake via `WlInputHost` + `WaylandInputPolicy` layer, `Backend.touch_pending`/`touch_verdict`; `runtime/input.blood` `handle_touch_press` covers bar/border/overview/sidebar/root with pseudo release codes 251/252; multi-touch/cancel/destroy handling; native headless + runtime tests). DRM/libinput tablet tool/pad translation is implemented in `wayland_drm.c` into `wayland_tablet.c` senders with pure policy (`backend/wayland/tablet_policy.blood`) and native injected test; residual hardware TODO(hw), libinput dial getter unavailable in installed header, parent coordinates assume unscaled output, `[[tablet_buttons]]` action dispatch unwired. Touch release focus policy left as documented UX question. |
| H15 | systray | partial → **fixed on `wt/systray`** | **Update (`wt/systray`):** embedded `org.kde.StatusNotifierWatcher` (plus `org.freedesktop.StatusNotifierWatcher` alias/interface) is served when no external watcher owns the bus name: `Properties.Get`/`GetAll` for `RegisteredStatusNotifierItems`/`IsStatusNotifierHostRegistered`/`ProtocolVersion`, `RegisterStatusNotifierItem` canonicalization (path-only uses sender unique name), `RegisterStatusNotifierHost`, `StatusNotifierItemRegistered`/`Unregistered`/`StatusNotifierHostRegistered` signals, internal discovery, NameOwnerChanged pruning and external-watcher coexistence/fallback (`services/dbus_runtime.blood`; existing `register_object` queue in `dbus_host.c` used unchanged). Icon resolution now tries themed `IconName` first and falls back to largest valid pixmap (`services/sni.blood` `resolve_tray_icon`/`icon_rgba`/`sni_icon_width`, cached `IconTheme`). Refresh watches `NewIcon`, `NewAttentionIcon`, `NewIconThemePath`, `NewStatus`, `NewTitle`, `NewToolTip`, `NewMenu`, matches senders via `GetNameOwner`, and flags DBusMenu `LayoutUpdated`; **`wt/qares`:** open statusbar tray menus re-fetch `GetLayout` once per coalesced `LayoutUpdated` and update/dirty only when rows changed. X11 host gates start/unmap/dock on `systray.show`, applies `systray.spacing`, follows the selected/pinned tray monitor's bar, and reports reserved XEmbed width; bar reserves SNI+XEmbed width and shifts SNI slots left (`ui/bar_runtime.blood`, `backend/x11/systray.blood` `TrayHost`, `session.blood`, `x11_tray.c`). `systray.menu_backend`/instantmenu was already wired and is verified by existing tests. Residual UX question: extended refresh signals and the fd.o watcher alias go beyond current Rust `watcher.rs` (only `NewIcon`/`NewIconThemePath`, `org.kde` interface); `systray.spacing` is wired to XEmbed host layout while SNI layout keeps its fixed minimum visual padding. Tests cover private-bus embedded watcher/flags/signals/refresh/name-loss, external coexistence, theme-first fallback, X11 show gate/width/bar targeting, bar width reservation/pinning/show gate, and runtime tray width/show sync. |

### 3.2 Medium severity (feature or policy gaps)

| ID | Area | Class | Gap and evidence |
|---|---|---|---|
| M1 | menus | partial → **implemented (`wt/menuptr`)** | **Update (`wt/menuptr`):** WM choosers are external instantMENU sessions (Rust architecture); action dispatch emits `instantwm-menu-request <action>` markers consumed by `intercept_menu_spawns` on key/bar/IPC/`apply_effects_rt` paths (no missing helper spawns; context-free `apply_effects` drops markers), and the in-process bar tray menu has `Menu.select_index` hover selection without focus theft plus press/release activation/cancel. Window-properties pointer selection is delegated to instantMENU; the Rust one-shot action-list UX is matched without inventing an editor. Original snapshot: in-process chooser/kb-only, missing pointer hit-test and IPC intercept. |
| M2 | size hints / aspect | missing → **fixed on `wt/hints`** | Original snapshot: `Client.min_aspect`/`max_aspect` exist (`core/model.blood:238-239,264-265`) but are never parsed or read. X11 `size_hints_at` ignores `HINT_P_ASPECT` and aspect words 11-14 (`backend/x11/x11_backend.blood:391-414`); Wayland props only carry min/max (`backend/wayland/wayland.blood:407-425`). Rust enforces aspect with `constrain_aspect_size` (`src/mouse/resize.rs:47-75`, called `mouse/drag/interactive.rs:420`). Blood hover float resize uses raw deltas (`mouse_runtime.blood:725-745`), title right-resize ignores size hints and border anchoring (`:1903-1911`), and `ResizeSelectedAspect` has no implementation. **Update (`wt/hints`):** `size_aspect_at` decodes `PAspect` into `WindowProps`/`Client` `min_aspect`/`max_aspect` (`backend/x11/x11_backend.blood`, `wm/manage.blood`); `SizeHints.constrain_with_aspect` + pure `constrain_aspect_size` enforce min/max/increments/aspect (`core/types.blood`); hover `FloatDrag` free/aspect resizes, title drag resizes (both axes, anchored opposite edges) and keyboard floating resize apply constraints (`wm/drags.blood`, `wm/title_drag.blood`, `wm/floating.blood`), keeping raw geometry for unconstrained clients and tree resize weights unchanged; named action `resize_selected_aspect` added to catalog/dispatch/config binding lookup (catalog 112) and resizes the selected float within hints/aspect. Residual: Wayland host `WmwlProps` has no aspect fields (xdg has no aspect hint); `runtime/client_messages.blood` property refresh copies aspect fields; Rust `constrain_size` min-aspect inversion corrected to `constrain_aspect_size` math (UX note). Tests: pure decode/constraint, adoption, hover/title/tree geometry, action dispatch. |
| M3 | floating snap state | partial → **fixed on `wt/hints`** | Original snapshot: `snap_advance` (`wm/floating.blood:174-210`) has no caller (no snap action/keybinding wiring). `float_resize_step` sets `c.snap = .None` without restoring saved free geometry (`:152-170`); `title_start_move` similarly clears snap without restoring geometry/border (`mouse_runtime.blood:1845-1857`); Rust `reset_snap` restores geometry, border, raise, animation, pointer warp and focus (`src/floating/snap.rs:33-148`; called from `src/mouse/drag/title.rs:129-131`). **Update (`wt/hints`):** snap saves free geometry/border, cycles with hint-constrained configure/warp/focus and restores free rect/border on `None` (`snap_advance`/`change_snap`); `reset_snap` restores saved geometry/border and raises, called before snapped float resize/move (`float_resize_step`, `float_move_step`, hover FloatDrag begin, `title_start_move`, `resize_selected_aspect`); `down_key`/`up_key` wire `snap_advance_state` in Floating lenses with tiled focus-stack fallback matching Rust `alt_tab_key`. Residual/UX: Rust `key_move` did not reset snap (Blood does per lifecycle); Rust `reset_snap` restores geometry/border/raise while warp/focus belong to `change_snap`/callers; direct `RESIZE_ASPECT` drag started from `runtime/input.blood` (out of scope) resolves the free rect in `float_drag_begin` and clears snap/restores model border on its first apply, but the one-effect `float_drag_apply` seam emits only `Configure` (no separate `SetBorder` effect). Tests: snap cycle/border save, reset raise, snapped resize/move restore, direct float-drag snap reset, down/up action snap + focus/warp, existing floating drag tests. |
| M4 | region selection (slop) | divergent | Blood draws the rectangle itself and spawns `slop_argv` with an extra positional geometry argument (`mouse_runtime.blood:3075-3077,3383-3399`); the gesture starts on press (`:3363-3371`) and does not consume asynchronous tool output or pin on release like Rust (`src/mouse/slop.rs:172-479`). Named `draw_window` only reconstitutes current geometry when reached through the action table (`wm/actions.blood:754-764`); only the key intercept/bar resize widget starts a real gesture (`runtime/runtime.blood:299-305`, `mouse_runtime.blood:2203-2212`). Verify tool contract for the extra positional arg; UX question if the self-drawn path is intentional. |
| M5 | hide / unmanage | partial → **fixed on `wt/focus`** | `hide` action sets `is_hidden` and emits `UnmapWin` with no focus handoff or scratchpad hide path (`wm/actions.blood:816-828`); `unhide_all` only clears flags (`:830-847`); unmanage calls `focus_commit(None)` (H2). Rust `hide_for_user`/`hide_with_focus` (`src/client/visibility.rs:68-120`, used in `actions/named.rs:237`) selects a replacement focus and handles scratchpads. **Update:** `hide_client_with_focus`/`show_window_state` (`wm/manage.blood:305-345`) select a z-order/preferred replacement through `focus_resolve` and map on `unhide_all`; scratchpad hide/show/restore use `hide_scratchpad_state`/`scratchpad_show_focused`/`restore_scratchpad_to_tags_state` (`wm/floating.blood:685-860`); unmanage resolves replacement focus (`wm/manage.blood:245-275`). Protocol `WM_STATE`/offscreen parking remains H8. |
| M6 | client rules / properties | partial | `PendingTmpRule` is accepted and stored by IPC (`ipc/ipc_server.blood:701-795`) but `manage_client` never calls `pending_tmp_take` (`wm/rules.blood:263` exists; `wm/manage.blood:113-121` only scans config rules). `launch_target` ignores pending launches and startup ids (`wm/manage.blood:43-61`; `wm/rules.blood:237`; X11 reads `_NET_STARTUP_ID` at `backend/x11/x11_backend.blood:1277-1279` and drops it). PropertyNotify calls `refresh_properties` (`runtime/runtime.blood:406-414,1214-1236`), which only updates title/hints/transient and always returns `[]`: no rule re-evaluation, urgency update, bar invalidation or transient stacking. Rust applies pending rules first (`src/client/rules.rs:190-235`) and re-runs rules/queues layout+bar on property changes (`:268-334`, transient at `:341+`). **Update (`wt/auditgaps`):** `manage_client` consumes matching `PendingTmpRule` before config rules and pending launch contexts by startup id/pid; `refresh_properties_outcome` applies metadata/urgency (`SetUrgency`)/never-focus/transient/dialog updates, re-runs config rules on title/class/instance changes without scratchpad promotion or pending-rule consumption, preserves tags/floating when unmatched, emits layout/bar invalidation (event handler sets dirty flags, re-resolves changed selection) and re-projects transient stacking; tests cover failing-before manage/property/urgency paths. **`wt/secicon`:** `refresh_properties` also updates/clears `Client` icon and sandbox metadata from backend props; `manage_client` matches explicit sandbox metadata rule fields (`Rule.matches_meta`; unsandboxed clients unchanged). Still open: config TOML parse keys for sandbox matchers and implicit sandbox app_id→class fallback policy. |
| M7 | spawn / hooks | partial | `hook_dispatch` computes `INSTANTWM_HOOK_EVENT`/`INSTANTWM_MONITORS`/`INSTANTWM_MONITOR` env pairs (`wm/desktop.blood:198-224`), but `monitor_hook_tick` discards the env and executes only the action (`runtime/runtime.blood:1572-1584,1699-1710`). Spawns do not set `DESKTOP_STARTUP_ID`, hook env, launch context or pending-launch tracking; `INSTANTWM_SOCKET` is documented as not exported (`runtime/runtime.blood:1685-1690`). Rust `prepare_spawn_command` sets startup id, hook env, display/launch env, stdio null and process group (`src/util.rs:97-119`, `src/hooks.rs:93-147`). **Update (`wt/auditgaps`):** `tick_monitor_hooks` stages `HookRun.env` on `CoreState.hook_env` around actions; runtime spawn helpers (`apply_effects_rt`/`spawn_argv_runtime`/`spawn_shell_runtime`) pass inherited env + `DESKTOP_STARTUP_ID` + hook env + `INSTANTWM_SOCKET` + display overrides, use null stdio/own process group and record `PendingLaunch` context for startup-id/pid rule matching; startup aliases/autostart/exec use the same plumbing. Residual: Wayland `XDG_ACTIVATION_TOKEN` token seam; `runtime/tray.blood` portal shortcut path still calls plain `apply_effects`; `INSTANTWM`/`INSTANTWM_BACKEND` process vars not set. |
| M8 | pointer warp / gestures | missing → **implemented (`wt/input2`)** | Original snapshot: no warp policy (`src/mouse/warp.rs:28-110`); always centred warps on monitor switch, IPC select, `warp_focus` and snap resize; no sidebar targets/swipe, bottom-bar swipe/click-hold or hot corners; `HoverOffer` had no sidebar variant. **Update (`wt/input2`):** `wm/warp.blood` adds pure `clamp_into` (10 px inset, exact Rust `>` edge comparison), `warp_target_for_monitor` (skip if pointer on target; unknown off-monitor), `warp_target_for_client` (skip inside total rect or on owning monitor's bar; unknown no-op), `warp_target_for_snap` (unresolved target centre), `warp_corner_for_edges`; `CoreState.pointer_pos` caches pointer samples from motion/raw-motion/enter/button/key (backend `pointer_location` on key). Wired into keyboard/IPC monitor switch/select via shared helpers (`select_monitor`, `ipc_select_monitor_id`), `warp_focus`, `follow_mon`, keyboard float move/resize, snap warp, and title-drag clamping/BottomRight right-drag warp (Super+right client drag keeps old live anchor — residual/UX). `wm/gestures.blood` implements `right_sidebar_rect`/`sidebar_target_at`/`bottom_bar_target_at`/`button_region_at` (`PointerRegion`), `SidebarDrag` whole-threshold volume steps (`ins assist volume +/-`, monitor-missing cancel, hover `HoverOffer.Sidebar` vertical-adjust cursor/offer restored on release) and `BottomBarDrag` swipe/click-hold state machine (width/30 latch left/right/up once, release fires exactly one of ScrollLeft/ScrollRight/ToggleOverview or click `ins launch` / hold `ins settings --gui` at >=400 ms, capture/cursor projection, wrong-button retained, monitor-missing cancel). `wm/hot_corner.blood` implements hardcoded top-right 20x4 activation/40x30 keep zones, latch once per entry/rearm on leave/monitor jump/capture, toggling the default edge scratchpad on the corner monitor via `toggle_edge_scratchpad_on_monitor` (select/focus, no warp, pending-hide reverse, no-op if absent/overview). **User-confirmed anti-thrash deviation from Rust:** nested keep-zone hysteresis + `HotCornerState.Unseen` startup latch ensure slow motion or boundary jitter cannot re-trigger/oscillate, and starting inside the corner latches silently until leave + re-entry; dedicated pure tests (`hot corner slow motion and boundary jitter cannot thrash`, `hot corner startup inside corner latches silently until leave and reentry`) and native runtime test (`hot corner at startup inside corner waits for leave and reentry`) cover it. `HoverOffer.Sidebar` added to the pure hover state/cursor/press plan. Tests: `runtime/input_gesture_tests.blood` (16 pure VM + 9 native runtime pointer sequences) and updated title-clamp expectations in `runtime/mouse_runtime_tests.blood`. UX/residuals flagged in PARITY wave update: hardcoded hot corners overlap top bar and no config keys; clamp edge quirk; unconditional snap warp/pre-hint centre; bar-band skip across outputs; fixed bottom-bar sub-actions; hot-corner early return vs Wayland same-sample motion; sidebar release occupancy filter; Super+right client corner warp omitted for native X11 stability. Final clean-store verification: `blood check` ok; full VM picked=1418 executed=951 passed=951 refused=467 0 failures; full native release under Xvfb picked=1418 executed=1406 passed=1406 refused=12 0 failures; release build ok. Failing-before: base lacks the new modules/symbols, and a temporary behavior-disable left the new test file at VM 14/16 passed + 2 failed (9 refused) and native 14/17 passed + 3 failed (8 refused). See docs/architecture/PARITY.md wave update for UX notes. |
| M9 | bar | partial → **status reset implemented (`wt/menuptr`)** | **Update (`wt/menuptr`):** `status_text_mode_reset`/`apply_bar_position` exits overview/placement/named mode (with reset effects) and consumes the status-text press before producer clicks or the status button map (Rust `bar.rs:313-330`), with runtime + pure regression tests; default-mode clicks and tag/title cells unchanged. Residual original snapshot: `BarChange` invalidation/coalescing (single `dirty_bar` flag), bar images; per-monitor `tag_slots` was already wired on `wt/monitors`. |
| M10 | animations | partial → **implemented (wt/anim2, geometry + border/framing)** | **Original snapshot:** generic `Configure` interpolation queue with fixed 167 ms default, speed scaling and distance threshold (`runtime/runtime.blood:1782-1985`); missing spawn (`src/animation.rs:141-198`), tag-slide (`:229-277`; Blood `scroll_view` immediate), layout-preview animation and per-effect durations (117/233/333 ms), while `animations.tiled_drag_preview`/`keyboard_placement_preview` were parsed but unused. **`wt/anim` update:** `runtime/animation.blood` now ports the Rust animation model: spawn slide (fixed 70 px from `target.y-70`, 167 ms, skipped fullscreen/hidden, triggered by management and floating placement without a Configure), tag-slide on adjacent `scroll_left`/`scroll_right`/focus-overflow key actions, bar tag-wheel and IPC adjacent view changes (incoming-only windows from ±70 px, sticky/old windows excluded, final view/focus/visibility restored), layout-preview outline transitions (`LayoutPreviewAnimation` 129 ms scaled by speed, retarget from displayed rect, keyboard-placement and tiled-drag switches; immediate when a switch or `animations.enabled` is false), role durations 117 ms floating keyboard moves, 233 ms edge-scratchpad/fullscreen and 333 ms decorative show from y=-50, and animated visibility projection so in-flight windows keep their displayed frame while hidden windows stay parked. `wm/actions.blood` placement sessions and `wm/drags.blood` tiled drags feed the preview queue; `runtime/events.blood`/`loop.blood` intercept MapRequest/key/bar/IPC paths. **`wt/anim2` update:** ports Rust's border-width interpolation (eased half-away-from-zero), near/far surface anchors (`SurfaceAnchor`/`axis_anchor`/`anchored_surface_location`/`continuous_with`), framed geometry and per-window `placed_border`/`from_border`/`to_border`/`displayed_border`; `tick` emits `SetBorder`+`Configure` per frame with exact static final frames; `enqueue_animations` withholds static borders during geometry transitions, re-emits them on immediate paths and feeds border-aware starts for spawn/tag-slide/show/snap/fullscreen/floating/key-move/retarget paths; `animated_visibility_plan` reports displayed borders; `wm/floating.blood` restores the preferred border before resolving a float rect. Rust has no opacity/scale animation to port. Residual: Smithay committed-size far-anchor offsets, offscreen resize configure phase and geometry-sync ack bookkeeping are host-internal; Blood's Wayland host applies configured size/border immediately and still sends per-size xdg configures per frame. Keyboard placement preview keeps Blood's existing swap-target placement model. Verified by `runtime/animation_tests.blood` (pure curves/durations/start rects/border/anchor/framing/queue + native runtime sequences at t=0/mid/end/idle) and native X11 host geometry test; full VM picked=1525 executed=989 passed=989 refused=536 0 failures (exit 2); full native release picked=1525 executed=1513 passed=1513 refused=12 0 failures (exit 2); release build ok. |
| M11 | actions | partial → **edge behaviour implemented (`wt/menuptr`)** | **Update (`wt/menuptr`):** `draw_window` emits a draw request intercepted into `slop_start` (key/bar/IPC/hooks); `toggle_bottom_bar` honors Rust `toggle/on/off` (+aliases) without mutating configured `bar.show_bottom`; `set_mode`/`mode_toggle` validate modes and reject `placement` with Rust's `begin_tree_placement` error (placement sessions still enter via `begin_tree_placement`); `parse_named_action_checked`/`execute_named_checked` report Rust-style typed/numeric/config/tag-range errors through IPC `RunAction` and direct dispatch no-ops instead of zeroing. The 22 overview-transition policy divergences were repaired on `wt/overview`. Original snapshot: geometry re-emit, ignored args, placement no-op, invalid numerics → 0. |
| M12 | IPC apply | partial → **input backend apply implemented (`wt/inputapply`)** | Original snapshot: `Input` runtime commands (`PointerAccel`, `AccelProfile`, `NaturalScroll`, `ScrollFactor`, `LeftHanded`) only mutate config and emit no apply effect or backend call (`ipc/ipc_server.blood:1674-1722`); there is no backend input-config operation in the `Backend` service (`runtime/backend.blood:58-95`). **`wt/inputapply`:** `Backend.apply_input_config(patches)` default no-op (`runtime/backend.blood`); nested `WaylandBackend` updates parent scroll factor via `wmwl_set_scroll_factor` (`wayland_scroll_factor_x10000`/`wayland_apply_input_config` in `backend/wayland/wayland_backend.blood`); DRM `WaylandDrmBackend` calls `drm_apply_input_config` over the live `WlHost.drm_input_devices` list via `WlHost.drm_input_config` (pure `drm_plan_input_configs` host args; selector fallback fixed to Rust's default tap-enabled patch); X11 config-only like Rust. `runtime/input_apply.blood` sorted-key `input_config_fingerprint` + `Runtime.input_config_fp` + `tick_input_config`; `session_apply_input_config` applies once at startup (first tick no-op); IPC Input, `Config Set`/`SetMany`, reload and `PersistConfig Set input.*` apply on the next tick only when changed; `ConfigEffect.Input` remains validation/storage-only. Tests: pure fingerprint/encoding/DRM plan; native recording-backend IPC socket Input, Config Set/SetMany, reload changed/unchanged, startup-once, nested and DRM backend seams. Failing-before temporary disable of tick/session backend calls: filtered native picked=30 executed=30 passed=27 failed=3 (backend call count `0 != 1`; log `/home/benjamin/stuff/.tmp/inputapply-failing-before.log`). Full VM picked=1498 executed=979 passed=979 refused=519 0 failures; native release under Xvfb picked=1498 executed=1486 passed=1486 refused=12 0 failures; check/build ok. Residual: wire format remains JSON rather than bincode (`ipc/ipc.blood:8-16`); X11 has no XInput apply (Rust parity, UX question); DRM/libinput hardware TODO(hw); C hotplug applies last stored cfg until next reapply; nested host scroll factor has no getter; `map_to_output` stored/fingerprinted but not applied to touch mapping; `PersistInput` disk-only until reload. |
| M13 | Wayland protocol / rendering surface | partial → **protocol expansion (wt/wlinput + wt/protocols)** | Host globals cover core shells, data device/primary, idle/session-lock/screencopy, XWayland shell, decoration (client-side only), activation, cursor-shape, fractional-scale, text-input-v3 + input-method-v2 (focus/enable/commit/preedit/commit-string/delete/serial/state, keyboard grab, popup role/rectangle, and **input-method popup surfaces now sized from buffer, positioned at focused text-input surface origin + text_input_rectangle, mapped only while active, composited in the popup layer and hidden on deactivate/focus-loss**; native pixel test), toplevel-icon (accepted/queryable and displayed in the bar title cell via `wt/secicon`), dmabuf/syncobj, presentation/viewporter/single-pixel/alpha/content-type/fifo/commit-timing/tearing, xdg-output/dialog/exporter/importer/toplevel-drag, pointer constraints/relative/warp/shortcuts-inhibit/virtual kb+pointer, foreign-toplevel, output manager/power, tablet-v2, pointer gestures, ext-workspace, transient seat. **wt/protocols additions:** `wlr-gamma-control-unstable-v1` (`wayland_gamma.c`; gamma_size 256, exclusive per output, 3x256 uint16 validation with invalid_gamma, cached query, GLES2 shader LUT applied by nested/headless renderer, identity restored on destroy; KMS hardware gamma TODO(hw)); `ext-image-copy-capture-v1` + `ext-image-capture-source-v1` (`wayland_image_capture.c`; output + foreign-toplevel sources, shm XRGB8888 constraints, scene/toplevel readback frames with transform/damage/presentation_time/ready, buffer-constraint failures, foreign-toplevel stop notifications, pointer-cursor session handshake + fallback 16x16 ARGB cursor frames; **wt/protocols2:** dmabuf_device/dmabuf_format constraints for single-plane 32-bit RGB formats + linux-dmabuf frame capture via EGLImage/FBO, paint_cursors composites real xcursor-theme pixels (file parser, built-in fallback), live cursor enter/leave/position/hotspot events on motion/cursor/source changes, theme cursor capture, headless theme/shm/dmabuf pixel tests; per-region damage still full-buffer only); `wp_drm_lease_device_v1` (`wayland_drm_lease.c` + `wayland_drm.c`; device handshake with optional drm_fd and empty connector list nested, connector offers/DRM lease create-revoke bridge hardware TODO(hw), empty/duplicate/wrong-device request errors, denial via finished, release/destroy; active-output handover TODO(hw)); `wp_security_context_manager_v1` (`wayland_security_context.c`; create_listener validation, single-shot metadata + set/commit errors, listener accepts connections into the host wl_display and survives creator disconnect until close_fd HUP, accepted clients tagged host-side and filtered from the security-context manager + privileged/control globals; metadata query APIs `wmwl_security_context_client_meta`/`wmwl_security_context_window_meta` with native tests; privileged filter expanded with layer-shell, xdg-output, idle-notify, xdg-foreign exporter/importer; `wt/secicon` wires metadata into `WaylandBackend.read_props` → `WindowProps`/`Client.sandbox` and explicit `Rule.matches_meta` matchers). Still missing: touchpad hints (re-checked 2026: no `wl_touchpad_hints` XML in wayland-protocols 1.45 or upstream wlr-protocols/Hyprland protocols), alt-tab/window-list icon rendering (external instantmenu), config TOML parsing of the new sandbox rule matcher keys, client cursor surfaces and buffer transforms (`wayland_host.h:676-704`). **`wt/hostwire`:** `WmwlProps`/`wmwl_window_launch_meta` expose peer pid/XWayland `_NET_WM_PID` and startup id, `WaylandDrmBackend.read_props` shares `wayland_read_window_props` (sandbox metadata, icon pixels, pid/startup id), and `xdg-activation` host token minting (`wmwl_activation_token_mint*`, TTL/prune) feeds `XDG_ACTIVATION_TOKEN` through `Backend.spawn_env`. Residual: Wayland activation token startup id attaches only when the token is presented before adoption props are read; app-created tokens get expiry lazily; exact peer-pid matching only (no process-group walk). `wt/protocols2` also validates gamma requested output resources + late-bound output clients and adds DRM-lease wrong-device/duplicate-connector error tests + input-method popup rectangle-update/null-commit tests; hardware KMS gamma/DRM lease handover remain TODO(hw). **wt/protocols2 test numbers:** full VM picked=1245 executed=845 refused=400 0 failures; full native release picked=1245 executed=1233 refused=12 0 failures; release build ok, `blood check` ok. **`wt/monitors`:** output-management is wired to `Backend.apply_monitor_config` for nested apply/state reporting (DRM hardware modeset TODO(hw)). Native roundtrips added in `wayland_more_protocol_tests.c` / `backend/wayland/protocol_more_tests.blood`; full VM picked=1213 executed=830 refused=383 0 failures; full native release picked=1213 executed=1201 refused=12 0 failures; release build ok. **`wt/secicon`:** `WaylandBackend.read_props` queries `wmwl_security_context_window_meta` and `WlHost.toplevel_icon_name/size/pixels`, carrying `SandboxMeta` (presence-tracked engine/app_id/instance_id) and the applied icon into `WindowProps`/`Client`; property notify refreshes/clears both and dirties the bar. `Rule.matches_meta` adds explicit sandbox field matchers (unsandboxed windows and rules without sandbox fields unchanged; no implicit app_id→class fallback). Bar title cells paint valid icons scaled to bar height through `PaintList.Blit` before title text, with title-text fallback on absent/invalid/cleared icons. Tests: pure metadata bitmask/props/icon validity, rule/adoption/non-sandbox, bar icon layout/fallback; native live xdg-toplevel-icon window painted into the bar title cell then cleared (pixel capture), native live sandboxed window `Backend.read_props`. Full VM: picked=1260, executed=858, refused=402, 0 failures; full native release: picked=1260, executed=1248, refused=12, 0 failures; `blood check` ok; release build ok. **`wt/wltouch`:** WM touch capture, tablet-v2 DRM/libinput wiring, and xdg-toplevel-drag WM handshake landed (new `WaylandInputPolicy` layer + `WlInputHost`; managed floating/tiled drags persist/reorder, host fallback preserved; `xdg_toplevel.move`/`resize` serials remain TODO). Full VM picked=1458 executed=960 refused=498 0 failures; full native release picked=1458 executed=1446 refused=12 0 failures; release build ok. **`wt/wlrender` (2026-12-25):** `wl_surface.buffer_transform` rendering is now implemented for all 8 transforms (content size swap before scale + UV corner projection; tested square all-8 and non-square 90 swap pixel checks, native). **`wt/cursor` (2026-12-25, base `4eb4e1c`):** `wl_pointer.set_cursor` client cursor surfaces landed in `wayland_input.c`/`wayland_render.c`/`wayland_hostwin.c`/`wayland_core.c`/`wayland_image_capture.c`: enter-serial + same-client/focus-gated validation, `WM_ROLE_CURSOR` with `wl_pointer.error.role` on conflicting roles and xdg/layer/lock/subsurface/input-popup rejection of cursor surfaces, NULL-surface hide, hotspot clamping `[0,w-1]x[0,h-1]`, ARGB/XRGB shm + solid overlay through the output scale/transform projection (premultiplied ARGB blend, XRGB opaque), buffer_scale/buffer_transform/viewporter source, committed-buffer timing, surface/pointer destroy + disconnect fallback to the WM shape cursor, parent compositor cursor hidden while effective, and `host_cursor_rgba` export to image-copy-capture cursor sessions/paint_cursors (output capture skips double-paint; toplevel captures paint the snapshot). New `wayland_cursor_tests.c` + 5 native tests in `backend/wayland/wayland_cursor_tests.blood`; `blood check` ok; release build ok; full VM picked=1494 executed=975 refused=519; full native release picked=1494 executed=1482 refused=12 0 failures; failing-before behavior disable (pointer_set_cursor no-op) failed all 5 new tests. Residual: attach x/y hotspot decrement not applied (unowned `wayland_surface.c` discards attach x/y), dmabuf cursor export unsupported, cursor-session capture snapshot logical/raw-mode scale residual, cursor subsurfaces not composited, WM non-default shape precedence vs client cursor UX question; see PARITY wave update. Also output scale/transform rendering + mirror fit landed (see H12 / PARITY wave note). **`wt/proto4` (2026-12-25):** buffer-transform fallback logical size, viewport commit validation, i64/clamped positioner solver (C+Blood), xdg popup `not_the_topmost_popup` + corrected reposition ordering + version-gated v4/v5 events, double-buffered layer-shell `set_layer`, pointer-constraint activation/region/defunct state machine, xdg-activation `already_used`, shortcuts `active` event; `xdg_wm_base` v5 and `zwlr_layer_shell_v1` v4 global bumps applied in `wayland_core.c`. **`wt/proto5` (2026-12-25, base `3453c51`):** synchronized subsurface commits (recursive sync rule, parent-gated cache/release, desync immediate, safe unmap/destroy/parent-destroy), ordered `place_above`/`place_below`/below-parent stacking, recursive subsurface input hit testing with parent-relative coords + per-surface input regions + actual-surface pointer/touch routing (unique subsurface ids), cursor attach x/y + `wl_surface.offset` hotspot decrement, cursor surface subsurface-tree compositing/export, and raw-proxy session-lock destruction regression (lock focus/session cleared in 4 destruction/disconnect orders). New `wayland_subsurface_tests.c` + 6 native tests and 2 new cursor tests; full VM picked=1518 executed=979 refused=539 0 failures; full native release picked=1518 executed=1506 refused=12 0 failures; failing-before log `/home/benjamin/stuff/.tmp/proto5-failing-before.log`. Residual logical capture scale/WM shape precedence UX/same-buffer reattach/focus re-enter; WM-touch subsurface auto-delivery; non-cursor attach offsets not relocating WM surfaces. **`wt/capcursor` (2026-12-25, base `b2b003f`):** dmabuf client-cursor capture/export landed: `host_cursor_rgba` accepts importable dmabuf buffers and mixed shm/solid/dmabuf cursor trees, rendering dmabuf-containing trees through the scene cursor GL path (`capture_cursor_tree_rgba` FBO + `glReadPixels`, premultiplied alpha, buffer_scale/transform/viewporter, child stacking) while shm/solid-only trees keep software export; ext-image-copy-capture pointer-cursor sessions inherit dmabuf export with live enter/leave/position/hotspot, constraint updates and shm/dmabuf frame targets; unsupported dmabuf formats/modifiers fail creation/export without crashing and dead-buffer attach is inert (shape cursor fallback after clear/destroy); buffer/surface destroy frees EGLImages/textures with no dmabuf buffer leaks. New native tests `wayland dmabuf client cursor exports pixels and capture frames` and `wayland dmabuf client cursor composites mixed subsurface tree` (existing 7 cursor tests pass; targeted cursor suite 39/39); failing-before disabling readback failed both new tests (`/home/benjamin/stuff/.tmp/capcursor-failing-before.log`). Full VM picked=1533 executed=989 passed=989 refused=544 0 failures; full native release under Xvfb picked=1533 executed=1519 passed=1519 refused=15 0 failures (3 concurrent shared-store superseded refusals); `blood check` ok; release build ok. Residual: cursor capture snapshots logical/raw-oriented on scale>1/rotated outputs, fractional scale integer host ABI, same-buffer reattach, WM shape precedence UX, focus re-enter reuse, non-opaque solid software export premultiply behavior, unsupported dmabuf cursor draws/exports nothing while active. |
| M14 | startup / session | partial → **X11 session env fixed on `wt/ewmh`** | X11 session does not export session environment (`src/backend/x11/session.rs:33-69` called from `startup.rs:39`): no `XDG_SESSION_TYPE=x11`, Wayland-var cleanup or `systemctl`/`dbus-update-activation-environment` (`session.blood:48-75`). `--print-config` is generated from the 43-key runtime registry (`core/startup.blood:68-91`), so it omits colours, keyboard, input, monitors, keybinds, desktop keybinds, rules, hooks, modes and tablet buttons; Rust serializes full default `UserConfig` (`src/startup/mod.rs:83-88`). `run_startup` runs aliases/autostart/exec without launch metadata or `INSTANTWM_SOCKET` (`runtime/runtime.blood:1681-1697`). **Update (`wt/ewmh`):** `session_env_plan` + `export_x11_session_env` run before `run_x11` (`session.blood`), skip a live nested Wayland session, set `XDG_SESSION_TYPE=x11`/desktop vars, unset `WAYLAND_DISPLAY`/`WAYLAND_SOCKET`, and call `wm_session_env_notify` for quiet `systemctl --user unset-environment` + `dbus-update-activation-environment` (`x11_core.c`). Still partial: `--print-config` full default config, `INSTANTWM_SOCKET`/launch metadata/hook env on startup spawns. **`wt/config`:** `--print-config` now emits the full default `UserConfig`-shaped TOML (all sections, full `[colors]`); `ENTER`-style aliases are rejected with canonical hints; residual remains `INSTANTWM_SOCKET`/launch metadata and hook env on spawns. **`wt/auditgaps`:** `run_startup` routes aliases/autostart/exec through runtime spawn helpers with `INSTANTWM_SOCKET`, `DESKTOP_STARTUP_ID`, pending-launch context and `CoreState.hook_env` support; child env filters `INSTANTWM_SOCKET_BIND`. **`wt/hostwire`:** child env also carries `INSTANTWM=1`/`INSTANTWM_BACKEND` exact spellings; nested/DRM spawns mint `XDG_ACTIVATION_TOKEN` (`Backend.spawn_env` for action/IPC/portal/hook spawns; 8-token startup pool for aliases/autostart/exec); launch matching covers Wayland peer pid and XWayland `_NET_STARTUP_ID`. Residual: token pool not bound to startup id, child-env-only process identity. |
| M15 | config keysyms | partial → **implemented (wt/config)** | Keysym name table has 112 hand-written entries (`config/config_decode.blood:14-76`); Rust resolves arbitrary XKB names via `xkb::keysym_from_name` (`src/types/keysym.rs:120-136`). Modifier parsing matches, but names such as `dead_*`, F13+, and the wider XF86 set cannot be bound. |

### 3.3 Low severity (cleanup, docs, niche features)

| ID | Area | Class | Gap and evidence |
|---|---|---|---|
| L1 | logging | implemented (core) | `instantwm/logging.blood` ports Rust `src/logging.rs`: `INSTANTWM_LOG` parsing (`off|error|warn|info|debug|trace`, default warn), severity gating, `instantwm [LEVEL]: message` format, `log_error/warn/info/debug/trace`; wired into `main` unknown-backend error, session display/WM/IPC startup errors and config-load error reporting; pure VM tests in `logging_tests.blood`. Residual: low-level spawn-error `eprintln` sites hold `Stdio` without `Host` and stay raw; `ctl` CLI output is raw. |
| L2 | wallpaper | implemented (`wt/wallpaper`) | **Update (`wt/wallpaper`):** `services/wallpaper.blood` ports the Rust single-pending-request/owned-helper lifecycle as a pure `WallpaperModel` (coalesce latest including in-flight arrivals, replace only after new spawn success, exit tracking and warnings, bounded shutdown deadline) plus tick-driven host `WallpaperProcess` (`spawn_io` own-group `swaybg -i <path> -m fill`, `try_wait` reap each tick, `IoChild.abort` on owned replacement, bounded TERM wait -> timeout warning -> force kill/reap, missing helper logs and recovers). `intercept_wallpaper_spawns` in `apply_effects_rt` consumes the exact swaybg spawn from IPC `Wallpaper`; `Runtime.close` and run-loop shutdown stop/reap it; `wallpaper_argv` is wired into `route_wallpaper_command` (fixing old `swaybg -i -m fill <path>` order). X11 stays `feh --bg-fill` direct spawn matching Rust (zombie-reaper difference flagged). No Rust config field/action exists. Original evidence: `wallpaper_argv` uncalled (`wm/desktop.blood:70`), IPC `Wallpaper` spawned external tools directly (`ipc/ipc_server.blood:1538-1552`; Rust `src/backend/wayland/wallpaper.rs`). |
| L3 | portal shortcuts | implemented (backend + input/grabs/menu hooks + visual prompt) (`wt/portal` + `wt/portalwire` + `wt/portalprompt`) | **`wt/portal` update:** `services/portal.blood` (client/policy/trigger parsing) + `services/portal_backend.blood` export `org.freedesktop.impl.portal.desktop.instantwm` (`org.freedesktop.impl.portal.GlobalShortcuts` CreateSession/BindShortcuts/ListShortcuts/ConfigureShortcuts, `org.freedesktop.impl.portal.Session`/`Request` objects and Close, version 2/1, frontend owner authorization and `NameOwnerChanged` cleanup, `ShortcutsChanged` and `Activated`/`Deactivated` signals). Bind validation mirrors Rust `parse_shortcuts` max 64/duplicate ids/bounds + strict trigger grammar/reserved WM chords (`portal_reserved_config`, `portal_parse_trigger`/`portal_trigger_text`); `services/portal_store.blood` persists `$XDG_STATE_HOME` or `~/.local/state/instantwm/global-shortcuts.toml` as Rust-compatible TOML with 0600 atomic durable writes, 1 MiB limit and generation ordering; `services/portal_prompt.blood` is a pure approval/edit/cancel/conflict state machine. Service startup is wired into `DbusRuntime.connect`/`session.blood` on a third connection (DO_NOT_QUEUE/no replacement; failure leaves the WM running); client-portal activations queue in `DbusRuntime.pending_shortcut_actions` and `runtime/loop.blood` dispatches them with `apply_effects_rt` (launch metadata) while config reload syncs reserved chords. Tests: pure VM prompt/store/trigger/config/queue + native private-bus service name coexistence, CreateSession/Bind/List/Configure/Close, persistence/remembered grants, Request.Close cancel, frontend loss, Activated/Deactivated pairing, DbusRuntime backend startup and runtime launch-metadata dispatch. **`wt/portalwire` update:** runtime key hook + X11 passive grabs + menu interception are wired. `Backend.sync_portal_triggers(triggers: Vec<(u16,u32)>)` default no-op (`runtime/backend.blood`); `X11Backend` keeps separate `portal_grabs`/`portal_triggers` cells, pure `portal_grab_plan` resolves normalized keysyms on current keymap column 0 × lock variants across all keycodes, `x11_reinstall_portal_grabs` ungrabs old/installs new honoring `GRAB_KEY_CAP`/`WARN_SLOT_GRAB_CAP`, and `grab_bindings` refreshes portal grabs from stored triggers (MappingNotify/lock/reload). Runtime `sync_portal_trigger_grabs` fingerprints `portal_backend_triggers` in `tick_dbus`, `tick_reload_and_theme` (plus live reserved-config -> `portal_backend_sync` for Config Set/actions), startup and loop shutdown. Granted X11 chord -> root grab -> `event_key_press` -> `portal_backend_press` -> Activated/Deactivated, consumed with no client delivery; Close/withdraw releases the grab. Wayland/DRM use the no-op default: host key policy defers every key and the portal branch keeps `consumed = true` (native test: client count unchanged while signals arrive). `apply_effects_rt` intercepts portal-triggered menu/draw requests. Tests: pure `portal_grab_plan`/`PortalTriggerList`/`portal_trigger_fingerprint`; native X11 private-bus + xev + xdotool grant/signals/client-unseen/withdraw/close release; native Wayland portal key-policy; native portal menu/draw interception; native config reload/Config Set reserved sync. Validation: `blood check` ok; full VM picked=1400 executed=938 refused=462 0 failures; full native release under Xvfb picked=1400 executed=1388 refused=12 0 failures; release build ok. Failing-before (temporary behavior-disable, source restored): no-op `sync_portal_triggers` -> X11 test failed at Activated wait; disabled reserved sync -> config reload/Config Set test failed; removed menu interception -> portal menu test failed spawning `instantwm-menu-request`. **`wt/portalprompt` update:** `services/portal_prompt_runtime.blood` ports Rust `ui.rs` approval/conflict/editor menus over the single `Runtime.menu_process` (`portal_prompt_tick` after `tick_dbus`, serialized with WM/tray choosers, pending requests queued, concurrent chooser requests refused) with Rust-compatible argv/markup/input contracts and `portal_backend_prompt_view`/`auto_allow`/`fail` helpers; Allow answers 0 + ShortcutsChanged/Activated, Cancel/dismiss answers 1, failure helper answers 2, Request.Close cancels the menu. Production sessions default to the visual prompt when DISPLAY/WAYLAND_DISPLAY and `instantmenu` are available; headless/no-display/no-presenter/spawn-failure falls back to headless auto policy. Pure + native fake-instantmenu tests cover Allow/Cancel/edit/retry/conflict/ConfigureShortcuts/Request.Close/missing binary/headless/concurrent presenter/error response. UX question: production default is now Rust-style blocking prompt when a presenter is available vs Blood's previous headless auto-grant; confirm default and prompt-vs-menu precedence. Residual: unavailable/contested X11 grabs are skipped without backend grant rejection (Rust `reject_trigger`); editor non-zero/Esc dismissal not distinguished from empty submit; no 300 s dialog deadline. Validation (`wt/portalprompt`): `blood check` ok; targeted `portal prompt` native release 13/13; full VM picked=1542 executed=990 passed=990 refused=552 0 failures (exit 2); full native release under Xvfb picked=1542 executed=1530 passed=1530 refused=12 0 failures (exit 2); release build ok; failing-before presenter-disable timed out at response 999 != 0 (log `/home/benjamin/stuff/.tmp/portalprompt-failing-before.log`).
| L4 | documentation | stale | `instantwm.1` (69 lines) lacks the Rust man page's command/modifier/key tables (313 lines); README layout says 110 actions (111); docs/architecture/PROTOCOLS.md now documents xdg_toplevel_icon bar title display (`wt/secicon`); output-management globals are wired to `Backend.apply_monitor_config` on `wt/monitors` (H12). |
| L5 | dead/placeholder helpers | cleanup | **`wt/input2`:** mislabeled `title_clamp_into` was removed; `wm/warp.blood::clamp_into` now matches Rust `warp::clamp_into` (10 px padding, inclusive `>` edge comparison) and is wired through title drags/actions. `snap_advance` is no longer dead (wired on `wt/hints` via `down_key`/`up_key` and snap lifecycle). Still stale/present: `floating_edges_at` (`mouse_runtime.blood:2359`), `ipc_reload` (`ipc/ipc_server.blood:278`), and unused parsed config fields listed in H11. Some are harmless, but they mislead symbol-presence checks. |

---

## 4. Repeatable audit checklist and script

### 4.1 Checklist

1. **Pin the snapshot.** Record Blood and Rust commit hashes, dates, production/test line counts, and list commits since the previous audit. Re-run whenever either side advances.
2. **Build both function inventories at every visibility.** Include `pub`, `pub(crate)`, private functions and `impl` methods; include nested Rust modules and Blood files with no obvious name match.
3. **Pair lifecycle handlers.** For every `begin`/`start`/`arm`/`press` handler, find its motion, preview, finish/release/cancel and completion policy. Missing halves (snap/drop) hide in the paired Rust file, not in the start handler.
4. **Grep the whole tree for semantic aliases.** Search the Rust name, its snake-word parts and likely Blood renames across all `.blood`, `.c` and `.h` files. Example: `resolve_move_drop` has no match; `snap_window_to_monitor_edges` has no match; `title_apply_bar_drop` exists but only covers title drags.
5. **Verify call sites and effects.** A definition is not parity: count non-test callers of `focus_resolve`, `snap_advance`, `overview_confirm`, `ipc_reload`, and inspect whether returned `Effect`s are applied (e.g. IPC pending effects bypass `intercept_menu_spawns`).
6. **Check backend seams.** For every new `Backend` method, inspect X11, Wayland nested and DRM implementations and defaults. `apply_monitor_config` has an X11 implementation and silent no-ops elsewhere; `begin_interactive` only matters on X11 but silently drops Super-drags elsewhere.
7. **Check protocol contracts, not just atoms.** For each X11 atom, find all writes/reads (root and client) and compare with `backend/x11/properties.rs`. For Wayland, compare advertised globals with host behavior and backend wiring, not just `wl_global_create`.
8. **Check effects at the tick boundary.** Trace config/action/reload effects until the poll loop applies them (`dirty_layout`, `dirty_bar`, monitor fingerprint, IPC pending effects, spawn env). This catches silent success paths.
9. **Require tests for the policy, not just the geometry.** Any pure planner test (e.g. `title_bar_drop_plan`) must be complemented by a runtime/model test that asserts destination transfer, snap state, focus handoff and border restoration, plus one regression per fixed gap.
10. **Mark UX questions explicitly.** Where Rust behavior is surprising or platform-specific (warp-always, hide-on-title-click, keyboard-only chooser), flag it for the user instead of baking it into tests.
11. **Update `docs/architecture/PARITY.md` rows with evidence and date/HEAD.** Do not leave `MISSING` rows after features land; do not mark a row `PORTED` when only the definition exists.
12. **Exercise the running app when the environment allows it.** Build/check first; run with the shared store and temp dir:
    `blood check --db /home/benjamin/stuff/instantWM-blood/.blood` (from Blood tree, with `TMPDIR=/home/benjamin/stuff/.tmp`), then targeted tests. This audit did not run Blood commands (static only).

### 4.2 Lead-generator script (static scan)

Save as `parity_scan.py` and run:

```sh
python3 parity_scan.py /path/to/instantWM /path/to/instantWM-blood
```

```python
#!/usr/bin/env python3
"""Heuristic Rust->Blood parity scanner (lead generator, not a proof).

Usage: python3 parity_scan.py /path/to/instantWM /path/to/instantWM-blood
1. Revision/size snapshot.
2. Non-test fn-declaration counts per Rust module and for Blood production files.
3. Public Rust function names absent from all Blood .blood/.c/.h identifier tokens.
Exact-name misses are only leads: renames and policy split across files are
common, so verify each by reading the call sites.
"""
import pathlib, re, subprocess, sys
from collections import Counter

rust, blood = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
rsrc, bsrc = rust / "src", blood / "instantwm"
fn_re = re.compile(r"^\s*(?:(pub(?:\([^)]*\))?)\s+)?(?:async\s+)?(?:unsafe\s+)?fn\s+([A-Za-z_][A-Za-z0-9_]*)")
tok_re = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")

def head(root):
    try:
        return subprocess.check_output(["git", "-C", str(root), "rev-parse", "--short", "HEAD"], text=True).strip()
    except Exception:
        return "?"

def group(rel):
    if rel in ("bar.rs", "overview.rs", "focus.rs", "keyboard.rs", "keyboard_layout.rs",
               "reload.rs", "animation.rs", "util.rs", "geometry.rs", "monitor.rs",
               "output_mirror.rs", "core_state.rs", "runtime.rs", "contexts.rs"):
        return {"bar.rs": "bar", "monitor.rs": "monitor/output", "output_mirror.rs": "monitor/output",
                "runtime.rs": "runtime/contexts", "contexts.rs": "runtime/contexts"}.get(rel, rel.rsplit(".", 1)[0])
    for pref, name in [("mouse/", "mouse"), ("layouts/", "layouts"), ("floating/", "floating"),
             ("bar/", "bar"), ("client/", "client"), ("config/", "config"),
             ("backend/x11", "backend/x11"), ("backend/wayland", "backend/wayland"),
             ("systray/", "systray"), ("shortcuts/", "shortcuts"), ("types/", "types"),
             ("actions/", "actions"), ("ipc/", "ipc"), ("startup/", "startup"),
             ("core_state/", "core_state"), ("backend/output", "monitor/output")]:
        if rel.startswith(pref):
            return name
    return "other"

def strip_test_mods(text):
    """Drop `#[cfg(test)] mod ... { ... }` blocks (brace-count heuristic)."""
    lines, out, i, pending = text.splitlines(), [], 0, False
    while i < len(lines):
        s = lines[i].strip()
        if s.startswith("#[cfg(test)]"):
            pending = True; out.append(""); i += 1; continue
        if pending and re.match(r"(pub(\([^)]*\))?\s+)?mod\s+\w+\s*\{", s):
            pending = False
            depth = lines[i].count("{") - lines[i].count("}")
            i += 1
            while i < len(lines) and depth > 0:
                depth += lines[i].count("{") - lines[i].count("}")
                i += 1
            out.append(""); continue
        pending = False; out.append(lines[i]); i += 1
    return "\n".join(out)

print(f"Rust  HEAD: {head(rust)}")
print(f"Blood HEAD: {head(blood)}")
bfiles = sorted(p for p in bsrc.rglob("*.blood") if not p.name.endswith("_tests.blood"))
tfiles = sorted(p for p in bsrc.rglob("*.blood") if p.name.endswith("_tests.blood"))
cfiles = sorted(p for p in bsrc.glob("*.c") if not p.name.endswith("-protocol.c"))
chfiles = sorted(p for p in bsrc.glob("*.h"))
print(f"Blood snapshot: {len(bfiles)} prod .blood / {sum(len(p.read_text().splitlines()) for p in bfiles)} lines; "
      f"{len(tfiles)} test .blood / {sum(len(p.read_text().splitlines()) for p in tfiles)} lines; "
      f"{len(cfiles)} host .c / {sum(len(p.read_text().splitlines()) for p in cfiles)} lines")

rc, rust_names = Counter(), set()
for p in sorted(rsrc.rglob("*.rs")):
    rel = p.relative_to(rsrc).as_posix()
    if "/protocols/" in rel or "tests" in p.name or "tests" in p.parts:
        continue
    g = group(rel)
    for line in strip_test_mods(p.read_text(errors="ignore")).splitlines():
        m = fn_re.match(line)
        if m:
            rc[g] += 1
            if m.group(1):
                rust_names.add(m.group(2))

btokens, blood_fns = set(), 0
for p in bfiles:
    text = p.read_text(errors="ignore")
    btokens.update(tok_re.findall(text))
    blood_fns += sum(1 for line in text.splitlines() if fn_re.match(line))
for p in cfiles + chfiles:
    btokens.update(tok_re.findall(p.read_text(errors="ignore")))

print("\nRust non-test fn declarations (heuristic):")
for k, v in rc.most_common():
    print(f"  {k:18s} {v}")
print(f"  {'TOTAL':18s} {sum(rc.values())}")
print(f"Blood raw fn declarations (production .blood only): {blood_fns}")
missing = sorted(n for n in rust_names if len(n) > 3 and not n.startswith("__") and n not in btokens)
print(f"\nPublic Rust fn names with no exact identifier match in Blood prod .blood/.c/.h: {len(missing)} / {len(rust_names)}")
print(", ".join(missing[:120]))
```

The scanner is deliberately a lead generator: exact-name matching flags
renames (`warp_to_point` vs `WarpPointer`, `open_from_title` vs
`wm_menu_open`), while lifecycle gaps such as snap/drop require the checklist
above. Run it as a first pass, then read the call sites.

### 4.3 Useful one-off probes from this audit

```sh
# Every non-test caller of a policy function
rg -n 'focus_resolve\(|focus_commit\(' instantwm --glob '*.blood' --glob '!*_tests.blood'

# Is a definition wired?
rg -n 'snap_advance|floating_edges_at|overview_confirm|ipc_reload|pending_tmp_take' instantwm --glob '*.blood' --glob '!*_tests.blood'

# X11 root/client property writes (expect a near-empty list for root topology)
rg -n 'change_property32|_NET_CLIENT_LIST|_NET_WORKAREA|_NET_CURRENT_DESKTOP' instantwm --glob '*.blood' --glob '*.c' --glob '!*_tests.blood'

# Backend methods that are default no-ops or stubbed
rg -n 'fn apply_monitor_config|fn begin_interactive|fn set_keyboard_layout' instantwm --glob '*.blood' --glob '!*_tests.blood'

# Tests touching drop/snap completion
rg -n 'finish_float_drag|handle_bar_drop|complete_move_drop|snap_window_to_monitor_edges' instantwm --glob '*_tests.blood'
```

---

## 5. Per-module counts

### 5.1 Findings from this audit (Section 3 tables)

| Module | High | Medium | Low | Total |
|---|---:|---:|---:|---:|
| mouse (incl. drag/drop, slop, warp) | 3 | 3 | 0 | 6 |
| backend/wayland (incl. protocols, touch) | 1 | 1 | 1 | 3 |
| focus / hover | 2 | 0 | 0 | 2 |
| config / keysyms | 1 | 1 | 0 | 2 |
| backend/x11 | 2 | 0 | 0 | 2 |
| client / rules / manage | 0 | 2 | 0 | 2 |
| tags | 1 | 0 | 0 | 1 |
| overview | 1 | 0 | 0 | 1 |
| reload | 1 | 0 | 0 | 1 |
| monitor / output | 1 | 0 | 0 | 1 |
| keyboard_layout | 1 | 0 | 0 | 1 |
| systray | 1 | 0 | 0 | 1 |
| floating | 0 | 1 | 0 | 1 |
| menus | 0 | 1 | 0 | 1 |
| util / hooks / spawn | 0 | 1 | 0 | 1 |
| bar | 0 | 1 | 0 | 1 |
| animation | 0 | 1 | 0 | 1 |
| actions | 0 | 1 | 0 | 1 |
| ipc | 0 | 1 | 0 | 1 |
| startup / session | 0 | 1 | 0 | 1 |
| logging | 0 | 0 | 1 | 1 |
| shortcuts / portal | 0 | 0 | 1 | 1 |
| docs | 0 | 0 | 1 | 1 |
| cleanup / dead helpers | 0 | 0 | 1 | 1 |
| **Total** | **15** | **15** | **5** | **35** |

### 5.2 Function-surface snapshot (not a parity ratio)

Counts below come from the Section 4.2 script's declaration scan. Blood
values are raw production `.blood` function declarations; Rust values are
non-test `fn` declarations excluding `tests` files and generated protocol
modules. Architectures differ (Blood combines modules and uses `impl`-style
free functions), so use these as relative-surface indicators, not a quality
score.

| Area | Rust fn decls | Blood fn decls | Blood files counted |
|---|---:|---:|---|
| mouse | 117 | 172 | `runtime/mouse_runtime.blood` |
| backend/wayland | 993 | 402 | `wayland_backend`, `wayland`, `wayland_drm`, `xwayland` |
| backend/x11 | 413 | 185 | `backend/x11/x11_backend.blood`, `backend/x11/x11.blood` |
| layouts | 219 | 154 | `layout.blood`, `layout_manager.blood`, `arrange.blood`, `insertion_targets.blood` |
| core_state | 177 | 50 | `core_state`, `keyboard`, `keyboard_layout`, `startup` |
| bar | 165 | 131 | `ui/bar.blood`, `ui/bar_runtime.blood` |
| systray | 125 | 153 | `backend/systray`, `dbus_runtime`, `sni`, `systray/icon_theme` |
| monitor/output | 93 | 11 | `backend/common/monitor_policy.blood` |
| config | 93 | 123 | `config.blood`, `config_toml`, `config_decode`, `config_runtime`, `config_load` |
| client | 88 | 20 | `wm/manage.blood`, `wm/rules.blood` |
| runtime/contexts | 86 | 116 | `runtime.blood`, `runtime/backend.blood` |
| actions | 67 | 54 | `wm/actions.blood` |
| ipc | 61 | 158 | `ipc_server`, `ipc`, `ctl` |
| shortcuts | 60 | 126 | `services/portal.blood`, `services/portal_backend.blood`, `services/portal_store.blood`, `services/portal_prompt.blood`, `services/portal_prompt_runtime.blood` (`wt/portal` + `wt/portalprompt`) |
| floating | 43 | 36 | `wm/floating.blood` |
| overview | 37 | 17 | `wm/overview.blood` |
| focus | 33 | 13 | `wm/focus.blood` |
| geometry | 13 | spread across `core/types.blood`, layout, mouse | — |
| animation | 12 | integrated in `runtime/runtime.blood` | — |
| util | 8 | integrated in `runtime/runtime.blood` | — |
| startup | 7 | 9 (+ desktop) | `core/startup.blood` |
| keyboard | 6 | 9 | `core/keyboard.blood` |
| keyboard_layout | 5 | 13 | `core/keyboard_layout.blood` |
| reload | 4 | 25 (mixed desktop file) | `wm/desktop.blood` |
| **Total scanned** | **3,492** | **2,249** | 62 production `.blood` files |

Test snapshot: 55 Blood `*_tests.blood` files, 25,451 lines, 990 top-level
`test "..."` declarations; no test exercises `finish_float_drag`/bar drop
targets, edge snapping, tag-switch focus handoff, modal focus refresh or
X11 EWMH property writes.

---

## 6. Suggested order of work after this audit

1. Focus transaction layer: add `focus_resolve`-based `focus(None)` and route
   view changes, unmanage, monitor switch and modal changes through it; assign
   `last_client`; implement `finalize_view_change` (H1, H2).
2. Port move-drop destination policy: `snap_window_to_monitor_edges`,
   `resolve_move_drop`, `complete_move_drop`, `handle_bar_drop`; give float,
   tiled and title drags one finish path; add destination tests (H4, H5).
3. Unify hover focus and Super/client drags across all three backends; remove
   the hard-coded chord trap or wire thresholded drags (H3, H6).
4. X11 protocol wave: root/client EWMH properties, `WM_STATE`, `WM_TAKE_FOCUS`,
   offscreen visibility transactions, focus border schemes and session env
   (H7, H8, M14).
5. Overview state/restore + chooser mouse input + IPC intercept (H9, M1).
6. Reload/config effect engine and monitor apply on Wayland/DRM/lid/metrics
   (H10, H11, H12, H13).
7. Wayland input (touch/tablet/gesture/input-method) and remaining protocol
   gaps (H14, M13); systray completeness H15 fixed on `wt/systray`.
