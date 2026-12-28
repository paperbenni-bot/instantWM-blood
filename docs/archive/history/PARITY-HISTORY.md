# Parity audit: instantWM (Rust) → instantWM-blood

Original audit date: 2026-12-23 at Blood HEAD `cfd004c` ("fix nested latency,
border round trips and launcher fallbacks") against Rust HEAD `dc307359`.
Rust tree: `/home/benjamin/stuff/instantWM` (`src/` 139,606 lines, inline tests
included). Original Blood counts: 99 `.blood` files, 45,193 lines including
tests (`cfd004c`).

**Re-audited 2026-12-24 at Blood HEAD `d582511` (Blood 0.0.22, branch
`wt/audit2`).** The function/behaviour-level audit is in
[`docs/audits/RUST-PARITY-AUDIT-2.md`](../audits/RUST-PARITY-AUDIT-2.md): 35 ranked gaps
with file:line evidence, root-cause analysis of why the original audit missed
snap/drop, a repeatable scanner, and per-module counts. Between `cfd004c` and
`d582511` there are 53 commits (228 changed files, +73,186/-15,312 lines).
Rows below marked **Audit 2** were re-verified at `d582511`, and the
summary/status counts and "next 10" reflect that HEAD. Rows not marked were
kept from the original audit and were not all re-verified function by
function. Blood snapshot at `d582511`: 62 production `.blood` files (37,654
lines), 55 test files (25,451 lines), 28 non-generated host `.c` files (22,600
lines). No Blood source was edited; the audit was static (no Blood commands).

Method (original): every Rust module was walked and its public surface
extracted; the Blood tree was searched for the corresponding symbols and
behaviour and both sides read where they disagreed. `STATUS.md` and the
previous `docs/architecture/PARITY.md` (commit `79451a4`) were claims to verify, not evidence.

Method (Audit 2): function-level inventories including `pub(crate)` and
private functions, nested modules and host C; call-site and effect-propagation
checks; alias greps across all Blood `.blood`/`.c`/`.h` files; Rust tests used
as the behavioural specification.

## Summary

| Status | Module rows (Audit 2) |
|---|---:|
| MISSING (no Blood implementation) | 3 |
| PARTIAL (something real is missing) | 37 |
| PORTED (all behaviour verified present) | 6 |

Plus the Blood-only modules listed at the end.

Audit 2 update: the port is broad and several large waves landed after
`cfd004c` (XWayland, in-process choosers, X11 RandR apply, Wayland protocol
wave 2, systray themed icons, selection/DnD, floating hover drags). The
remaining problems are mainly missing wiring and missing completion halves:
focus is not re-resolved on tag changes or unmanage/monitor switches; move
drop + edge snap (`resolve_move_drop`, `snap_window_to_monitor_edges`,
`complete_move_drop`, `handle_bar_drop`) are absent; hover focus ignores
`ffm_float`/trigger guards; Super+drag is a no-op on Wayland/DRM and bypasses
the model on X11; X11 EWMH root/client properties and `WM_STATE` are missing;
overview does not restore card geometry or call `overview_confirm`; reload
drops includes, restarts nothing and config runtime omits four sections.
See `docs/audits/RUST-PARITY-AUDIT-2.md` for the ranked list and evidence.

**Focus wave update (branch `wt/focus`, 2026-12-24, based on `9ba90f9`):**
Audit 2 H1 (view-change focus handoff), H2 (focus lifecycle/last-client/modal
reconcile), H3 (trigger/float-aware hover policy) and the focus side of M5
(hide/unhide/unmanage) are implemented and covered by new model/runtime tests
(`wm/focus_parity_tests.blood`, `runtime/hover_policy_tests.blood`,
`runtime/focus_runtime_tests.blood`). Full VM: picked=1111, executed=775,
refused=336, 0 failures; full native: executed=1099, refused=12, 0 failures;
release build ok. Residual focus-related items: root EWMH desktop property
sync (H7), full overview card state/restore (H9), move-drop edge snap (H4/H5)
and the remaining mouse/chord policy (H6).

**X11 protocol wave update (branch `wt/ewmh`, 2026-12-24, based on `c001aa4`):**
Audit 2 H7 (X11 EWMH/ICCCM property surface), H8 (X11 visibility
transactions) and the X11 session-environment part of M14 are implemented.
X11 now publishes `_NET_SUPPORTED`, a `_NET_SUPPORTING_WM_CHECK` window with
`_NET_WM_NAME`, `_NET_NUMBER_OF_DESKTOPS`, `_NET_CURRENT_DESKTOP`,
`_NET_DESKTOP_NAMES`, `_NET_DESKTOP_VIEWPORT`, `_NET_DESKTOP_GEOMETRY`,
`_NET_WORKAREA`, `_NET_CLIENT_LIST`, `_NET_ACTIVE_WINDOW` and per-client
`_NET_WM_DESKTOP`/`_NET_CLIENT_INFO`/`WM_STATE`; `WM_TAKE_FOCUS` is delivered
to clients advertising it; modal client messages update `_NET_WM_STATE`;
adoption restores `_NET_CLIENT_INFO`; tag-hidden windows are parked offscreen
by an ordered server-grab visibility transaction with Map/Unmap notification
suppression; hide/show write `WM_STATE` Iconic/Normal and restore geometry and
stacking; `x11_session` exports `XDG_SESSION_TYPE=x11`/desktop variables and
clears stale Wayland variables before startup. Verified by VM/native tests in
`backend/x11/x11_backend_tests.blood`. Full VM: picked=1124, executed=779,
refused=345, 0 failures; full native: picked=1124, executed=1112, refused=12, 0 failures; release build ok.
Residual: X11 lid/mirror/refresh/scale/VRR policy (H12), full overview
state/restore (H9), move/drop/snap (H4-H5), and the non-X11-backend M14 items
(`--print-config` full template, launch metadata/`INSTANTWM_SOCKET`).

**Config/reload wave update (branch `wt/config`, 2026-12-24, based on
`c001aa4`):** H11, H10 (as far as the allowed files permit), the
`--print-config` part of M14 and M15 are implemented. Runtime
get/set/toggle/list now cover `colors.*`, `keyboard.*`, `input.<id>.<field>`
and `monitors.<id>.<field>` with validation and ConfigEffect results;
named actions and IPC config paths apply bar policy/metrics/keyboard effects
and monitor changes reach the runtime apply tick; `Config Unset` keeps Rust's
`config unset requires --persist` rejection while `PersistConfig Unset` (and
Set/SetMany/Toggle) validates, writes, applies live state and inherits
defaults from disk/includes. Reload uses the include-aware loader, restarts
the status source when `status_command` changes, re-emits exec/keyboard/focus
effects and resyncs UI metrics/theme palette. `--print-config` emits the full
default TOML (full colour tables, keyboard, empty bindings/rules/hooks/
modes/input/monitors, etc.) with a valid-TOML round-trip golden test. Keysym
names now cover 2232 libxkbcommon names (dead keys, F13+, XF86, legacy
scripts, `0x` numeric form), reject `Enter`/`esc`/`pageup`/`pagedown`/`U+`
like xkbcommon, cross-check every table entry against libxkbcommon in a
native test, and emit canonical hints in unknown-key config errors.
Residual: cursor theme/size host apply, font rasterizer reload, root EWMH
desktop props (H7), custom `[colors]` overrides in `Backend.set_colors`,
`window.decor_hints`/animation preview/per-monitor `tag_slots` renderer
consumers, X11 session env (M14). (Input apply landed on `wt/inputapply`;
Wayland/DRM keymap install on `wt/keymap`.)

**Overview wave update (branch `wt/overview`, 2026-12-24, based on `69b4522`):**
Audit 2 H9 is implemented: `OverviewState` now stores `window_order`,
per-window `restore_geometry`, `active_window` and `last_pointer_position`;
entry snapshots pre-overview geometry/order, arrange reconciles order and
snapshots windows mapped during overview, and confirm/cancel restore geometry,
tags, focus and z-order. Hover and keyboard navigation update only the
overview-local selection (no real `mon.selected`/`FocusWin`), `focus_commit`
reconciles through `follow_focus`, `overview_confirm` is the production exit
path, named/typed actions apply the Rust confirm/cancel/preserve transition
table (22 recorded divergences fixed), and card gestures (tap select/confirm,
upward drag close, other drag cancel) are wired through runtime
press/motion/release with title/tag gestures suspended. Covered by
`wm/overview_tests.blood`, `wm/qa_regression_tests.blood`,
`wm/actions_tests.blood`, `runtime/runtime_tests.blood`. Full VM:
picked=1181, executed=814, refused=367, 0 failures; full native: picked=1181,
executed=1169, refused=12, 0 failures; release build ok. UX questions: Rust
card drag has no grid-slot reorder; plain Esc/Return/arrows/Tab override
desktop bindings while overview is open (Return would otherwise spawn a
terminal).

**Monitor/output wave update (branch `wt/monitors`, 2026-12-24, base
`69b4522`):** H12 is implemented within the allowed files; the audit rows
below retain the original snapshot. Implemented:
- X11 RandR: `OutputAssignment` now carries `refresh_hz`, `vrr` and a
  rotation-aware framebuffer rect; `monitor_apply_requests` resolves
  `mirror_of` explicitly (true clone at the source rect/mode/orientation,
  centered 1:1 crop or disable through the Rust mirror fit ladder), selects
  modes by requested refresh (0.1 Hz tolerance) and feeds
  `monitor_vrr_requests`; host adds `_VARIABLE_REFRESH` property writes
  (`wm_randr_set_vrr`), UPower `LidIsClosed` probing (`wm_lid_state`,
  cached) and refresh/rotation metadata. X11 lid policy ports
  `LidOutputPolicy`, connector classification, transient suppression and
  saved-CRTC restore; lid transitions surface as `.RandrChanged`. Planned
  scale stays assignment data at CRTC scale 1.0 (same as Rust X11, which
  cannot scale CRTCs).
- Wayland/DRM: `WaylandBackend.apply_monitor_config` projects resolution,
  refresh, scale, transform, position and enable through the nested host
  (`wmwl_apply_output_config`); `wmwl_outputs`/`outputs()` report transform,
  scale and refresh, and disabled outputs drop out of active outputs.
  `WaylandDrmBackend.apply_monitor_config` plans with `drm_monitor_plan` and
  applies enable/disable plus `LidPolicyState` suppression/restore/relayout
  through existing `wmwl_drm_set_output_enabled`; per-output DRM mode,
  position, transform and scale remain explicit **TODO(hw)** (no host CRTC
  modeset entry point in the allowed files). DRM lid transitions surface as
  `.RandrChanged`.
- Runtime/bar: `reconcile_monitors` keeps the model when outputs are empty,
  resyncs configured UI metrics for existing and hotplug monitors, seeds new
  monitors' bar policy/scale, returns `.KillWin` for removed monitor bars and
  `.Configure` for surviving bars whose rect/metrics moved; `paint_bars`
  reconfigures changed bar windows; `session.blood` applies monitor config at
  startup; per-monitor `tag_slots` resolves at bar render time (named >
  wildcard > `bar.tag_slots`). Monitor config applies on startup, config
  fingerprint tick and RandR/lid events for every backend.
- Verified by pure/native tests in `backend/common/monitor_policy_tests.blood`,
  `backend/x11/x11_backend_tests.blood`, `runtime/runtime_tests.blood`,
  `ui/bar_runtime_tests.blood`, `backend/wayland/wayland_tests.blood` and
  `backend/drm/wayland_drm_tests.blood`. Full VM: picked=1185, executed=815,
  refused=370, 0 failures; full native: picked=1185, executed=1173,
  refused=12, 0 failures; release build ok. Residual/UX questions: X11 scale
  planning is unsupported on CRTCs like Rust (no logical transform scaling);
  nested Wayland advertises/reflects scale and transform but the host
  renderer still composes unscaled/unrotated scene coordinates; DRM
  mode/position/transform/scale hardware paths are TODO(hw); Wayland
  `mirror_fit` contain/cover remains the X11-style fit ladder.

**Wayland render projection wave update (branch `wt/wlrender`, 2026-12-25, base
`7d0c834`):** closes the nested-Wayland scale/rotation/mirror_fit gaps tracked
by H12 / M13 without touching the monolith host header or other agents' files.
Implemented:
- Output projection (`wayland_core.c`, `wayland_render.c`, `wayland_hostwin.c`,
  `wayland_output_ext.c`): raw framebuffer remains the configured mode size
  `h->width x h->height`; logical output geometry is
  `ceil(vT(mode) / scale)` (`output_logical_size` in
  `backend/common/monitor_policy.blood`, matching Rust
  `OutputHeadConfiguration::logical_size`). `render_scene` maps every scene
  quad (layers, toplevels/popups, borders, bars, lock surfaces) from logical
  WM coordinates through `T.invert` + scale into raw pixels; texture UVs are
  carried through the same affine transform so pixels rotate/flip, not merely
  clip. All 8 wl_output transforms (normal/90/180/270/flipped/flipped-90/
  flipped-180/flipped-270) and integer scale are tested bit-exactly with
  quadrant bars; unscaled normal output is byte-identical to the previous
  rendering path. Host/framebuffer size syncs on `apply_output_config` /
  output-management apply, and `host_pointer_parent_motion` / touch callbacks
  invert the projection so host-window clicks land in root logical WM
  coordinates (pointer round-trip tested per transform + scale 2). `wmwl_screen`
  and `WaylandBackend.outputs()` now report logical geometry (`outputs()` keeps
  raw mode in `WmwlOutput` and refreshes logical rect from transform/scale).
- Mirror fit (`backend/common/monitor_policy.blood`, `wayland_render.c`,
  `backend/wayland/wayland_backend.blood`, `backend/wayland/wayland.blood`): pure `MirrorProjection`
  ports Rust `MirrorProjection::fit` (contain/cover ratio min/max, half-away
  `round`, truncating centered offsets, None on degenerate sizes),
  `mirror_projection_fit_rotated` (transformed source/target dims) and
  `mirror_projection_unproject` (bars rejected). Renderer mirror path
  (`wmwl_set_output_mirror`) fits source scene content into the output's
  transformed mode area with contain letterboxing or cover cropping, clips
  source overhang and bars; `wayland_apply_monitor_config` forwards planned
  mirror assignments when a source head exists (single nested head has no
  distinct source, DRM hardware mirror TODO(hw)). Native pixels verify contain
  bars, cover crop, all four quadrants and an outside-content element clipped
  from bars.
- Buffer transforms (`wayland_render.c`): `wl_surface.set_buffer_transform`
  (all 8 values) is now applied to surface content dimensions (90/270 swap
  logical w/h before buffer scale) and UV sampling, including non-square
  arbitrary buffers without xdg geometry; viewporter destination/source still
  composes (source crop is expressed in transformed surface physical space).
- Tests/validation: pure `backend/common/monitor_policy_tests.blood` mirror fit/
  unproject/rotated fit + output logical size; native `wayland_render_tests.c`
  + `backend/wayland/wayland_tests.blood` output projection/pointer, mirror pixels and
  buffer-transform pixels; updated Wayland output-config test to logical
  rect/screen. `blood check` ok; release build ok; full VM picked=1452
  executed=961 passed=961 refused=491 0 failures; full native release under
  Xvfb picked=1452 executed=1440 passed=1440 refused=12 0 failures.
  Failing-before: base lacks the new pure symbols/mirror types (pure tests
  cannot compile); temporary behavior-disable (skip projection setup + ignore
  buffer transform, source restored) failed exactly the 3 new native pixel
  tests (`raw corner ... got 171a21`, mirror contain/cover mismatch, buffer
  transform 1 mismatch).
- Residual/UX questions: (1) client cursor surfaces remain ignored —
  `wayland_input.c pointer_set_cursor` needs a `WmwlPtr`-keyed cursor surface/
  hotspot table (with wl_surface destroy listeners) and renderer overlay draw
  at pointer hotspot; not in owned files. (2) `xdg-output` logical_size still
  reports raw `h->width/h->height` (`wayland_desktop_ext.c` unowned) and
  `wayland_image_capture.c` still sends frame transform normal and raw mode
  size; screencopy regions use raw framebuffer coords. (3) fractional output
  scale is end-to-end on the nested Wayland path: `wmwl_apply_output_config`
  accepts integer (1..16) or milli (>16, e.g. 1500=1.5x) compatibly, host stores
  `scale_milli` as source of truth, `wl_output.scale` advertises integer ceil,
  `wp_fractional_scale` preferred_scale is `milli*120/1000`, logical sizing/mapping
  uses fractional scale, `wmwl_outputs` reports `scale_milli`, and the Blood
  backend passes milli. DRM/hardware and multi-head fractional policy remain
  residual. (4) single nested head can never
  realize a distinct mirror source; renderer path + backend forwarding are
  ready for multi-head/DRM. (5) `wl_surface.buffer_transform` swaps renderer
  content/clip; `wayland_surface.c` `surface_logical_w/h` now applies the
  same 90/270/flipped swap (before buffer-scale division) to WM geometry
  without explicit xdg geometry (fixed on `wt/proto4`; explicit geometry still
  wins). Viewporter source + non-normal buffer transform composes by treating
  the source rect in transformed surface space (flagged for UX/protocol check).
  (6) Output transforms rotate the logical desktop inside the raw mode-sized
  host window (matching Smithay's raw framebuffer projection); captures are
  raw oriented rather than automatically upright — confirm screenshot UX.

**Wayland client cursor wave update (branch `wt/cursor`, 2026-12-25, base
`4eb4e1c`):** closes the `wl_pointer.set_cursor` client cursor gap left by
`wt/wlrender` / M13. Files: `wayland_host.h`, `wayland_input.c`,
`wayland_render.c`, `wayland_hostwin.c`, `wayland_core.c`,
`wayland_image_capture.c`, new `wayland_cursor_tests.c` + `package.blood`,
new `backend/wayland/wayland_cursor_tests.blood`; docs. Implemented:
- Protocol/lifecycle (`wayland_input.c`, `wayland_host.h`): `set_cursor`
  validates the latest `wl_pointer.enter` serial (`WmwlPtr.enter_serial`/
  `has_enter`, set on seat-get-pointer enter and focus enter), requires the
  same client and no conflicting role (`WM_ROLE_CURSOR`; conflicts post
  `wl_pointer.error.role`; a cursor-role surface is rejected by
  xdg/layer/lock/subsurface/input-popup role checks), grants the cursor role
  even when the focus gate leaves the image unchanged, applies the update only
  when the requesting client owns pointer focus or passes the current cursor
  surface, hides on a NULL surface, clamps hotspots to
  `[0, logical_w-1] x [0, logical_h-1]`, and stores surface/hotspot per main
  seat with a wl_surface destroy listener. Per-tick commit-generation sync
  (also called from render/capture) refreshes committed content/texture and
  fires capture cursor changes; surface destroy, last-wl_pointer destroy and
  client disconnect clear the cursor and restore the WM/compositor shape
  cursor. A client's client-cursor state only presents while its client owns
  pointer focus; WM/Blood `Backend.set_cursor` shape state is preserved for
  fallback.
- Rendering (`wayland_render.c`, `wayland_hostwin.c`, `wayland_core.c`):
  `render_scene` draws the effective client cursor surface overlay above the
  scene/bars (including session lock), using only the committed buffer
  (`attach_pending ? held_prev : buffer`), buffer_scale/buffer_transform/
  viewporter source logical sizing and UVs, rounded logical origin
  `(pointer - clamped_hotspot)` through the wlrender output scale/transform
  projection, premultiplied ARGB blend (`GL_ONE, GL_ONE_MINUS_SRC_ALPHA`),
  opaque XRGB draw mode and `u_alpha` support; NULL/uncommitted buffers draw
  nothing. Pointer motion marks the host dirty while a client cursor is
  effective; the parent compositor cursor is hidden with
  `wl_pointer.set_cursor(NULL)` while a client cursor/hide is active and
  restored via `host_ensure_cursor` on fallback.
- Capture/export (`wayland_hostwin.c`, `wayland_image_capture.c`):
  `host_cursor_rgba` exports the effective client cursor (ARGB/XRGB shm and
  single-pixel, logical surface size, transform/scale/viewporter-aware,
  premultiplied RGBA, clamped logical hotspot) and returns 0 for explicit
  hide/bufferless; `image_capture_cursor_changed` follows set_cursor, commit
  sync, destroy and disconnect so ext-image-copy-capture pointer-cursor
  sessions emit live enter/leave/hotspot transitions and capture client
  cursor pixels; output `paint_cursors` skips the manual pass because the
  scene readback already includes the client overlay (toplevel frames still
  paint the exported snapshot).
- Tests/validation: `wayland_cursor_tests.c` + 5 native headless tests in
  `backend/wayland/wayland_cursor_tests.blood` cover quadrants/hotspot/negative+large
  clamp/premultiplied alpha (`ONE, 1-SRC_ALPHA`)/XRGB, stale serial, null
  hide, WM shape coexistence, replace, commit timing (uncommitted attach,
  bufferless surface), cursor buffer_transform 90, buffer_scale 2, surface
  destroy + abrupt disconnect fallback, focus leave/re-enter serial, output
  scale 2 + output transform 90 projection pixels, role errors both directions
  (`wl_pointer.role`, `xdg_wm_base.role`), host_cursor_rgba snapshot,
  ext-image-copy-capture cursor session frames + live leave/enter, output
  paint_cursors single composite, and scaled snapshot. `blood check` ok;
  release build ok; full VM picked=1494 executed=975 passed=975 refused=519
  0 failures; full native release under Xvfb picked=1494 executed=1482
  passed=1482 refused=12 0 failures. Failing-before: temporary behavior
  disable making `pointer_set_cursor` a no-op (source restored) failed all 5
  new native tests (base foreground `204060` at cursor pixels, export query
  returned the 16x16 shape cursor hot 0,0, role error not emitted); log
  `/home/benjamin/stuff/.tmp/cursor_failing_before.log`.
- Residual/UX questions after `wt/proto5` (dmabuf export closed on
  `wt/capcursor`; see that wave note): (1) `wl_surface.attach` x/y (and
  `wl_surface.offset` v5+) hotspot decrement is now applied to the active
  cursor surface, and cursor subsurface trees are composited and exported
  (item (5) below closed); (2) dmabuf cursor buffers draw in-scene and are
  now exported through GL readback on `wt/capcursor` (shm/solid trees keep the
  direct software path); (3) cursor capture snapshot/hotspot/position
  are logical coordinates and capture frames remain raw-oriented as in
  wlrender, so output scale>1 / rotated output pointer-cursor session exports
  are not physically scaled; (4) WM non-default shape does not override a
  focused client cursor (Blood has no default/None shape distinction and the
  requirement keeps client cursor precedence; Rust's `icon_override` would
  show resize/crosshair over client surfaces) — confirm UX; (6) same-buffer
  re-attach before commit is hidden for that frame (distinct buffer attach
  timing keeps the previous committed buffer); (7) focus-gated cursor falls
  back to the shape cursor on focus leave and re-shows the last stored client
  cursor on re-enter even if the client does not re-issue set_cursor (new
  set_cursor calls still require the new enter serial).

**Protocol semantic residuals wave update (branch `wt/proto4`, 2026-12-25,
base `4eb4e1c`):** closed/advanced the remaining `docs/audits/ADVERSARIAL-WAYLAND.md`
§4 semantic items within owned files: buffer-transform fallback logical size;
commit-time `wp_viewport` `out_of_buffer`/fractional-source `bad_size`
validation with reset semantics; i64/clamped xdg positioner solver in
`wayland_xdg.c` + `backend/wayland/wayland.blood` with INT32-extreme cross-check grid
and live extreme popup configure checks; `xdg_popup.destroy`
`not_the_topmost_popup` (posted on the client's `xdg_wm_base`), corrected
`repositioned`-before-`configure` ordering/validation and version-gated v4
`configure_bounds`/v5 `wm_capabilities`; double-buffered layer-shell
`set_layer`; pointer-constraint activation state machine (focus/pointer-enter
+ region containment with protocol-permitted warp, double-buffered non-NULL
`set_region`, oneshot defunct, `unlocked`/`unconfined` on deactivation and
surface destruction); xdg-activation `already_used` on double commit and
post-commit setters; shortcuts-inhibitor `active` event on creation.
**Core bump applied:** `wayland_core.c` advertises `xdg_wm_base` v5 and
`zwlr_layer_shell_v1` v4, so v3 reposition/repositioned, v4/v5 xdg events and
real `set_layer` are reachable and tested. Further residuals: `set_region(NULL)` immediate clear for
legacy test compatibility; shortcuts `inactive` has no host recovery trigger
and `seat` is ignored (single seat); layer `set_size(0,h)` leniency kept as
documented policy; menu/overview inhibited-key suppression unchanged (UX
question). Tests added in `wayland_more_protocol_tests.c` /
`backend/wayland/protocol_more_tests.blood`; existing Wayland protocol/adversarial
suites stay green. Full validation numbers and failing-before log are in
`docs/audits/QA-FINDINGS-WL2.md` and `docs/architecture/PROTOCOLS.md`.

**Wayland subsurface/cursor/session-lock residual wave update (branch
`wt/proto5`, 2026-12-25, base `3453c51`):** closes `docs/audits/ADVERSARIAL-WAYLAND.md`
§4 items 1, 2 and 10 plus cursor residual notes from `wt/cursor`/QA-FINDINGS-WL2.
`wayland_surface.c` adds effectively-synchronized subsurface commit caching
(recursive own/parent sync rule; parent-applied atomic state, immediate
desync/`set_desync`, safe unmap/destroy/parent-destroy) and ordered sibling
stacking with below-parent/above-parent `place_above`/`place_below` positions
consumed by draw and hit testing; `wayland_core.c` recursively hit-tests
committed subsurface trees with parent-relative coordinates, per-surface input
regions, root clipping, actual-surface pointer/touch delivery and root window
ids (subsurfaces now get unique ids); `wayland_input.c` fixes child-local
pointer/touch coordinate origins. Cursor: `wl_surface.attach` x/y and
`wl_surface.offset` commit deltas decrement the active client cursor hotspot
(Smithay/Anvil semantics, v5+ non-zero attach raises `invalid_offset`); cursor
surface subsurfaces are composited at cursor position in stack order with
offsets and exported as composited shm/solid cursor-tree snapshots.
`wmwl_test_lock_destroy_uaf` raw-proxy regression covers lock-surface/resource/
surface destruction and disconnect orders asserting lock focus/session state
clears with no stale pointer. New native tests: `wayland subsurface
synchronized commits, desync and nested tree`, `wayland subsurface stacking
above and below parent and siblings`, `wayland subsurface recursive input hit
testing and coordinates`, `wayland client cursor applies attach x/y hotspot
decrement`, `wayland client cursor composites and exports subsurface tree`,
`wayland session lock destroys surface and resource without stale focus`.
Residuals/UX: dmabuf cursor capture export was closed on `wt/capcursor`
(see below); cursor capture snapshots logical while outputs raw-oriented on
scale>1/rotation; same-buffer cursor re-attach frame; WM shape vs client
cursor precedence (UX question); focus re-enter reuses last client cursor; WM
touch-capture mode auto-delivers subsurface-of-toplevel hits (still to the
actual child/client) instead of WM gesture claim; non-cursor WM-managed attach
x/y offsets stored but not relocating windows; viewport/fifo sync-child staging
accumulated per commit; invalid place references ignored for compatibility.
Validation: `blood check` ok; release build ok; full VM picked=1518 executed=979
passed=979 refused=539 0 failures; full native release under Xvfb picked=1518
executed=1506 passed=1506 refused=12 0 failures; failing-before log
`/home/benjamin/stuff/.tmp/proto5-failing-before.log`.

**Wayland dmabuf cursor capture/export wave (branch `wt/capcursor`,
2026-12-25, base `b2b003f`, Blood 0.0.22):** closes the dmabuf client-cursor
capture residual from `wt/cursor`/`wt/proto5`. Files: `wayland_render.c`,
`wayland_hostwin.c`, `wayland_host.h`, `wayland_cursor_tests.c`,
`backend/wayland/wayland_cursor_tests.blood`, docs. `wayland_image_capture.c` needed
no production change (cursor-session frames already flow through
`host_cursor_rgba`; dmabuf frame targets already write through the EGLImage
FBO). Implemented:
- `host_cursor_rgba` accepts importable dmabuf cursor buffers
  (`dmabuf_supported` format/modifier check; unsupported formats/modifiers
  still fail creation/export without crashing and the shape cursor fallback
  remains when the client cursor is cleared/destroyed). Query calls
  (`out == NULL`) return the logical tree bounds/hotspot without rendering.
- `capture_cursor_tree_rgba` (`wayland_render.c`) renders the whole committed
  cursor surface tree into an offscreen RGBA FBO with the same
  `draw_cursor_surface_tree` path as the scene (premultiplied
  `GL_ONE/GL_ONE_MINUS_SRC_ALPHA`, buffer_scale/buffer_transform/viewporter
  source+destination, alpha modifier, child offsets/stacking, opaque XRGB
  draw modes), reads back with `glReadPixels` and flips to top-down RGBA.
  Preflight verifies every visible node's texture/EGLImage is usable; GL
  state (FBO/viewport/scissor/blend/active texture/pack alignment/projection/
  host dimensions/gamma) is saved and restored. Trees with any visible dmabuf
  node use this GL path (including mixed shm/solid/dmabuf children); shm/solid
  only trees keep the existing direct software export.
- `wayland_hostwin.c` bounds/export helpers accept dmabuf nodes and route
  mixed trees through the GL readback; `buffer_draw_mode` fallback mirrors the
  Blood dmabuf XRGB opaque table for hosts opened without backend hooks.
- Tests: two new native headless tests in `wayland_cursor_tests.c` /
  `backend/wayland/wayland_cursor_tests.blood` (existing 7 cursor tests still pass):
  `wayland dmabuf client cursor exports pixels and capture frames` covers
  dmabuf export RGBA, scene pixels, pointer-cursor session enter/position/
  hotspot, shm and dmabuf cursor-session frame pixels, live buffer update,
  motion/hotspot/hide/enter events, premultiplied alpha export+scene blend,
  buffer_scale 2, buffer_transform 90, viewporter source crop + destination,
  unsupported modifier/format rejection with inert dead buffer and shape
  fallback, and surface/buffer destroy cleanup with no dmabuf `WmwlBuffer`
  leaks; `wayland dmabuf client cursor composites mixed subsurface tree`
  covers a dmabuf root with shm, solid (viewporter-dest 4x4) and dmabuf
  children, overlap stacking, export bounding box, cursor-session frame and
  synchronized dmabuf child commit timing.
- Failing-before: temporary disable of `capture_cursor_tree_rgba` (source
  restored) failed both new tests (`dmabuf export failed`, `dmabuf tree export
  pixels wrong`); log `/home/benjamin/stuff/.tmp/capcursor-failing-before.log`.
- Validation: `blood check` ok; release build ok; full VM picked=1533
  executed=989 passed=989 refused=544 0 failures; full native release under
  Xvfb picked=1533 executed=1519 passed=1519 refused=15 0 failures (3 refusals
  were concurrent shared-store `superseded K2 test run` entries; logs
  `/home/benjamin/stuff/.tmp/capcursor-{vm,native}-full.log`). Targeted cursor
  suite: 39/39 passed.
- Residual/UX: cursor capture snapshot/hotspot/position remain logical while
  output captures are raw-oriented on scale>1/rotated outputs (unchanged
  wlrender UX policy); fractional output scale now works end-to-end on nested
  Wayland (milli ABI/config/logical/fractional-scale; wl_output integer ceil);
  DRM/multi-head fractional policy remains residual;
  same-buffer cursor re-attach timing; WM non-default shape vs focused client
  cursor precedence (UX question); focus re-enter reuses last client cursor;
  non-opaque solid cursor software export retains its existing premultiply
  behavior while mixed dmabuf trees use the scene GL path; unsupported dmabuf
  cursor buffers still draw/export nothing (no crash) rather than substituting
  a shape cursor while the client cursor is active.

**Keyboard layout wave update (branch `wt/keymap`, 2026-12-24, based on `69b4522`):**
H13 is implemented. `core/keyboard_layout.blood` resolves active layout/variant/options/model/swap-escape into `KeyboardLayoutPlan`/`XkbKeymapPlan` (`layout_plan`, `layout_plan_at`, `layout_plan_argv`, `layout_keymap_plan`). Actions, IPC keyboard/reload and config runtime keyboard changes emit a focused `.SetKeyboardLayout` effect routed by `runtime.apply_effects` to `Backend.set_keyboard_layout`. X11 spawns `setxkbmap` with the plan argv; nested Wayland and DRM call `wmwl_set_keyboard_layout` (`wayland_input.c`), rebuild the host xkb keymap with `xkb_keymap_new_from_names`, re-send `wl_keyboard.keymap` to existing keyboard clients and the input-method grab, update WM keysym translation/bindings and refuse later parent keymap clobbering once configured. `run_session` applies the configured layout at startup for x11/nested/drm. Verified by pure VM tests, action/IPC/config tests, native X11 fake-setxkbmap argv test, native Wayland focused-client keymap event/WM keysym/shortcut test, native DRM shared-host keymap test. Full VM: picked=1178, executed=809, refused=369, 0 failures; full native: picked=1178, executed=1166, refused=12, 0 failures; release build ok. Residual: DRM/libinput hardware paths TODO(hw); X11 argv keeps Blood's split `-option` shape (same semantics).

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
Residual/UX: XWayland still lacks `WM_TAKE_FOCUS` delivery, X11↔Wayland DnD,
keyboard grabs, XI2/tablet/touch and Xauthority auth; `_NET_SUPPORTED`
advertises the Rust tray atoms even though the nested host has no XEmbed tray;
the client's own X server border width (e.g. xterm 1 px) is not stripped
(compositor-drawn borders are separate).

**Mouse chords wave update (branch `wt/h6`, 2026-12-24, based on `255c569`):**
H6 mouse chord policy is implemented. `EffectiveConfig.buttons` holds the
compiled mouse table: all 58 Rust `config/buttons.rs` `btn!` rows plus the
Blood compatibility `Super+Shift+LMB -> toggle_floating` chord that the old
hard-coded `chord_action` declared (the Rust table itself has no such row).
TOML `[[buttons]]` (`target`, `modifiers`, `button`, `action`) merges over
defaults in place, `action = "none"` unbinds, and both array and persisted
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
picked=1224, executed=1212, refused=12, 0 failures; release build ok. UX
questions (Rust matched by default): (1) the audit/task called
Super+Shift+LMB a Rust-table chord, but Rust's 58-entry table has no such
binding; it was kept as an explicit 59th Blood compatibility default — drop it
or upstream it? (2) Rust Root Right launches `ins launch` exactly like Root
Left (no desktop context menu); (3) Rust Root ScrollUp hides and ScrollDown
shows the edge scratchpad; (4) ClientWin MODKEY|MOD1 Right duplicates MODKEY
Right (`ResizeMouseFromCursor`) and Blood now has two toggle chords (MODKEY
Middle and Super+Shift+LMB); (5) the default BottomBar `bottom_bar_drag` only
has a click fallback to `ins launch` until the M8 gesture state machine lands.
**`wt/qares` update:** thresholded Super+client click-vs-drag promotion
(`DRAG_THRESHOLD`) is now wired: `client_press` arms a `TitleDrag` capture for
`client_move_drag`/`resize_mouse_from_cursor` configured chords, stays a click
until >5 px Manhattan motion (Super+click preserved), then hands off to the
tiled move/tree-resize policy or shared `FloatDrag` (including the
client-origin pointer-quadrant resize edges). X11 decodes CSD
`_NET_WM_MOVERESIZE` into the same runtime move/resize drags. Residual: tag
Ctrl+left drag keeps a Blood fallback to the plain tag-drag row so bulk
transfer release modifiers work.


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
Audit 2 M10's native-motion residual is closed to the extent Rust actually
animates. A direct read of Rust
`src/backend/wayland/compositor/window/animations/{mod,transition,offscreen}.rs`,
`render/borders.rs` and the tree-wide animation code shows **no opacity or
scale transition exists** (`alpha_modifier` is a client protocol state, not a
WM animation), so none was invented. Beyond rectangle interpolation Rust
animates border width, near/far surface anchors and border-aware framing:
`runtime/animation.blood` now ports `interpolate_borders` (ease-out progress,
half-away-from-zero rounding), `SurfaceAnchor`/`SurfaceAnchors::between`/
`axis_anchor`/`anchored_surface_location`/`continuous_with`/`closest_axis_anchor`,
and `framed_rect` (outer bounding box around the outer-origin/content-size
frame). `WindowAnimation` carries `from_border`/`to_border`/`displayed_border`
and anchors; `AnimationQueue` tracks `placed_border` per window so a
transition starts from the displayed width while the model already holds the
target. `AnimationQueue.tick` emits `SetBorder` + `Configure` per frame
(interpolated border then exact/interpolated outer-origin/content-size frame;
final frame snaps to the static target rect and border exactly).
`enqueue_animations` reads the batch's latest `SetBorder`/model width as the
target, withholds the static border while a geometry transition is active,
re-emits it for immediate paths (disabled/speed/distance/first-sight/gesture),
and feeds border-aware starts for spawn, tag slide, decorative show,
snap/fullscreen/floating transitions, key moves and Configure retargets;
`wm/floating.blood` `set_placement` restores the preferred border before
resolving the floating rect like Rust. `animated_visibility_plan` reports the
displayed border width for in-flight windows so X11 parking and visibility
hashes stay border-accurate. Ported anchors/offscreen helpers are pure and
tested; Rust's Smithay committed-size far-anchor offset, offscreen resize
configure phase and geometry-sync ack bookkeeping remain host-internal
residual because Blood's Wayland host applies configured content size/border
immediately (its `wmwl_configure`/`wmwl_set_border` already use the same
outer-origin/content-size and border-ring semantics). Verified by
`runtime/animation_tests.blood` (23 pure VM tests + 11 runtime tests incl.
border grow/shrink, asymmetric anchors, zero border, final exact target,
disabled policy, toggle-floating border restore, native probe sequence at
t=0/quarter/end with idle cleanup) and a native X11 host geometry test
(`backend/x11/x11_backend_tests.blood`: SetBorder + Configure frames land on real
X server geometry/border). `blood check` ok; release build ok;
full VM picked=1525 executed=989 passed=989 refused=536 0 failures (exit 2); full native release under Xvfb picked=1525 executed=1513 passed=1513 refused=12 0 failures (exit 2).
Failing-before (temporary behavior-disable, source restored):
targeted `runtime/animation_tests.blood` VM (no per-frame `SetBorder` emitted + no displayed-border visibility) picked=34 executed=23 passed=20 failed=3 refused=11; same native run picked=34 executed=34 passed=29 failed=5 refused=0 (logs `/home/benjamin/stuff/.tmp/anim2-failing-before-vm.log`, `/home/benjamin/stuff/.tmp/anim2-failing-before-native.log`); source restored and all targeted tests pass. UX sanity / questions: ease-out rounding means a default 3 px
border can reach its target width before spatial progress ends (3→0 already
rounds to 0 halfway), matching Rust's rounding math; X11 may issue a second
Configure request on frames where `SetBorder` changes width because its
border effect re-applies cached geometry (backend behavior, same final
state); Blood's Wayland host sends xdg configure size updates every frame
(pre-existing geometry-animation behavior; Rust's single mid-animation
configure via geometry_sync/offscreen timing is a host C residual outside
this owner set).

**Protocols 2 wave update (branch `wt/protocols2`, 2026-12-24, based on `60808bb`):**
The remaining host-side Wayland protocol gaps from the `wt/protocols` wave are
closed where they are feasible without KMS/GPU hardware:
`ext_image_copy_capture_v1` now advertises `dmabuf_device`/`dmabuf_format`
constraints for GL-importable single-plane 32-bit RGB formats, captures
client linux-dmabuf wl_buffers by rendering into their EGLImage through an
offscreen FBO, composites the real xcursor theme image (parsed from
`$XCURSOR_THEME`/`XCURSOR_PATH`, fallback bitmap when unreadable) when
`paint_cursors` is requested, emits live cursor `enter`/`leave`/`position`/
`hotspot` transitions on pointer motion, cursor changes and source updates,
and exports the same theme/fallback pixels for cursor-capture frames. Native
headless tests verify fake-theme pixel export, cursor paint/option-off,
motion/leave/reenter events, and a real dmabuf frame written through a
card0 dumb-buffer dma-buf export (ARGB8888, upright). `wlr_gamma_control`
validates the requested wl_output resource and covers late-bound output
clients with the same exclusive-control/table persistence test.
`wp_drm_lease_v1` adds wrong-device and duplicate-connector protocol-error
tests around the existing denial/release paths; hardware `drmModeCreateLease`
and connector handover remain TODO(hw). `wp_security_context_manager_v1`
exposes sandbox metadata through `wmwl_security_context_client_meta` and
`wmwl_security_context_window_meta` (presence bitmask + engine/app_id/
instance_id strings) with native query tests, and expands the sandbox global
filter with layer-shell, xdg-output, idle-notify and xdg-foreign exporter/
importer (normal clipboard/text-input/cursor-shape/xdg-decoration/activation
stay available). Input-method popup tests now also cover cursor-rectangle
update repositioning and null-buffer commit hide/re-attach show. Touchpad
hints were re-checked against wayland-protocols 1.45 and the Hyprland/
wlr-protocols 2026 protocol lists: no such XML exists, so no global is
invented. The `wt/secicon` follow-up wires both remaining WM pieces:
`WaylandBackend.read_props` carries the sandbox metadata (presence bitmask +
engine/app_id/instance_id) into `WindowProps`/`Client` and explicit
`Rule.matches_meta` sandbox matchers, and carries applied xdg-toplevel-icon
pixels into `Client` and the bar title cell (scaled to bar height, title-text
fallback on absent/invalid/cleared icons, property-notify refresh dirties the
bar). Pure + native tests cover metadata decoding/adoption/rules and a live
icon window rendered into the bar title cell. Full VM: picked=1245, executed=845,
refused=400, 0 failures; full native release: picked=1245, executed=1233,
refused=12, 0 failures; release build ok.

**Security metadata + toplevel-icon display wave update (branch `wt/secicon`, 2026-12-24, base `4252850`):**
`WaylandBackend.read_props` now queries `wmwl_security_context_window_meta` and
`WlHost.toplevel_icon_name/size/pixels`, attaching `WindowProps.sandbox`
(presence-tracked `sandbox_engine`/`app_id`/`instance_id`; empty for
unsandboxed windows) and `WindowProps.icon`. `manage_client` adopts both onto
`Client`, `refresh_properties` updates/clears them on property notifications,
and `event_property` marks the bar dirty so title/icon changes repaint. Window
rules gain explicit `sandbox_engine`/`sandbox_app_id`/`sandbox_instance_id`
matchers (`Rule.matches_meta`; `Rule.matches` unchanged; `pending_tmp_take_meta`),
used by `manage_client`; rules without sandbox matchers and unsandboxed windows
behave unchanged. Open policy question: sandbox `app_id` is not implicitly used
as a `class`/`instance` fallback because that is ambiguous/impersonable, and
`config/config_toml.blood` does not parse the new matcher keys yet (outside the
files edited here). Icon display: `bar_title_icons` feeds per-title icons to
`paint_snapshot_with_icons`, which scales/resamples a valid icon to the bar
height and emits a `PaintList.Blit` before the title text; both X11
(`wm_draw_image`) and Wayland (`wmwl_draw_image`) backends already blit
`PaintItem.Blit`. Absent, cleared or malformed icons fall back to the existing
title text layout. Tests cover pure props/bitmask/validity decoding, rule
matching on metadata, adoption and non-sandbox unchanged, icon blit/fallback
paint lists, a native live `xdg-toplevel-icon` window pixel capture in the bar
title cell (then cleared icon fallback), and a native live sandboxed window
`Backend.read_props`. Failing-before: on base `4252850` the same live
xdg-toplevel-icon window produced 0 title-cell blits (`assert blits == 1`
failed with `0 != 1`), and the new metadata tests cannot compile without the
new `WindowProps`/`Client`/`Rule` fields. Full VM: picked=1260,
executed=858, refused=402, 0 failures; full native release: picked=1260,
executed=1248, refused=12, 0 failures; `blood check` ok; release build ok.

**Remaining gaps wave update (branch `wt/auditgaps`, 2026-12-24, based on `4252850`):**
M6, M7, the spawn/session half of M14 and the `send_to_mon` transfer strategy
are implemented.
- M6: `manage_client` consumes the first matching `PendingTmpRule` before
  config rules and consumes pending launches by `DESKTOP_STARTUP_ID`/pid
  (`pending_tmp_take`/`pending_launch_take`); `refresh_properties_outcome`
  updates title/class/instance/size hints/never-focus/urgency
  (`SetUrgency`), modal/transient/dialog state, re-runs config rules on
  property changes without scratchpad promotion or pending-rule consumption,
  preserves tags/floating state when unmatched, and reports layout/bar
  invalidation; `event_property` sets `dirty_bar`/`dirty_layout`, re-resolves
  focus when the selected window changes and re-projects transient stacking
  (`z_order_sync_effects`).
- M7/M14: spawn plumbing uses `new_startup_id`/`spawn_environment_pairs`/
  `env_entries_from_pairs` (`runtime/runtime.blood`): inherited env +
  `DESKTOP_STARTUP_ID` + `CoreState.hook_env`
  (`INSTANTWM_HOOK_EVENT`/`INSTANTWM_MONITORS`/`INSTANTWM_MONITOR`) +
  `INSTANTWM_SOCKET` from the bound IPC path + display env overrides;
  children get null stdin/stdout/stderr and their own process group;
  successful action/startup launches record `PendingLaunch` context
  (monitor/tags/floating, pid, TTL) consumed at manage. `tick_monitor_hooks`
  stages each `HookRun` env around action execution; `run_startup`
  (aliases/autostart/exec_once/exec) routes through the runtime spawn
  helpers; `INSTANTWM_SOCKET_BIND` is filtered from child env.
- `send_to_mon`: `plan_send_to_monitor` + `SendToMonitorStrategy`
  (`FloatingProportional` for floating, `DirectTransfer` otherwise,
  `Model.id_in_direction` wrap). Floating preserves relative work-area
  position, updates saved floating geometry and raises (persistent z-order +
  sync effects); preserve/follow focus, MRU/`last_client`, raise and warp
  match Rust.
- Tests: pure env-builder/startup-id/planner/property/rule tests plus native
  hook-spawn env capture and property-event rule/urgency invalidation in
  `runtime/runtime_tests.blood`, `wm/rules_tests.blood`,
  `wm/focus_parity_tests.blood`. Full VM: picked=1269, executed=867,
  refused=402, 0 failures; full native release: picked=1269, executed=1257,
  refused=12, 0 failures; release build ok. Failing-before evidence
  (temporary behavior-disable, source restored): `wm/rules_tests.blood` +
  `wm/focus_parity_tests.blood` 33 executed / 25 passed / 8 failed (2 pending
  launch, 2 pending tmp rule, 3 property rule/urgency/transient stacking, 1
  floating send_mon); spawn-env VM filter 2/2 failed; native monitor-hook
  spawn 1/1 failed; native property-event rule/urgency 1/1 failed.
- Residual/UX: Wayland `XDG_ACTIVATION_TOKEN` minting needs the backend token
  seam (the pure builder supports explicit display env pairs and the Wayland
  host already exports WAYLAND_DISPLAY/XWayland DISPLAY), and Wayland adoption
  props still drop host pid/startup_id (owned by `backend/wayland/wayland.blood`), so
  pending-launch context matching is X11-adoption-only for now; `INSTANTWM`/
  `INSTANTWM_BACKEND` process vars are not set; portal-shortcut actions in
  `runtime/tray.blood` still call plain `apply_effects` without launch
  metadata; ShellSpawn diagnostics now go to /dev/null like Rust's prepare
  policy (the shell launcher's "no launcher found" stderr message is no
  longer visible on the WM log); follow_mon always emits a client-centre
  warp effect (Rust skips the warp when the pointer is already inside).
  Rust behaviour flagged as odd but matched: `send_to_mon` raises a floating
  client even without follow while `DirectTransfer` does not raise the
  persistent z-order; a title/class property change re-runs rules and can
  suddenly retag/re-float an already-managed window.

**Host props + spawn metadata wave update (branch `wt/hostwire`, 2026-12-24, base `65616cf`):**
The Wayland/DRM host-metadata and runtime launch-env residuals from `wt/auditgaps` are wired.
- Wayland adoption props: `WmwlProps` gained `startup_id`; `wmwl_window_launch_meta`
  (`wayland_core.c`) reports peer pid via `wl_client_get_credentials` (SO_PEERCRED)
  for Wayland surfaces and `_NET_WM_PID` + `_NET_STARTUP_ID` for XWayland windows
  (`wayland_xwayland.c` refreshes `_NET_STARTUP_ID` into `XwlWindow`/`WmwlProps`).
  `wmwl_props_to_window_props` copies pid/startup id into `WindowProps`, and
  `wayland_read_window_props` merges host launch metadata with the sandbox and
  xdg-toplevel-icon queries. `manage_client`/`pending_launch_take` therefore match
  launched Wayland (peer pid) and XWayland (startup id/pid) clients, not only X11.
  Tests: pure props conversion + pending-launch adoption (`wm/rules_tests.blood`),
  native activation/launch-meta query (`backend/wayland/protocol_more_tests.blood`), native
  XWayland `_NET_WM_PID`/`_NET_STARTUP_ID` props (`backend/x11/xwayland_tests.blood`).
- `XDG_ACTIVATION_TOKEN` minting seam: `wmwl_activation_token_mint` /
  `wmwl_activation_token_mint_ttl` mint single-use tokens into the xdg-activation
  host ring with a 5 s expiry pruned before dispatch/flush; token consumption tags
  the activated Wayland surface with its launch startup id. Reused and expired
  tokens are rejected (native test presents a token → NetActiveWindow activation
  → reuse rejected → expired rejected). `Backend.spawn_env(startup_id)` (default
  empty, implemented by nested Wayland and DRM) returns `XDG_ACTIVATION_TOKEN`
  pairs; `apply_effects_rt`/action-portal/IPC spawns use backend-aware spawn
  helpers, and the nested/DRM sessions pre-mint an 8-token startup pool consumed
  by plain startup spawns (`run_startup` aliases/autostart/exec) so those paths
  also get a token without changing locked `runtime/loop.blood`.
- DRM props: `WaylandDrmBackend.read_props` now calls the shared
  `wayland_read_window_props` helper, so DRM-managed Wayland windows receive
  `SandboxMeta`, applied `xdg-toplevel-icon` pixels, pid and startup id. Native
  DRM test covers icon + sandbox windows; pure conversion tests cover pid/startup.
- Portal shortcuts: `runtime/tray.blood` shortcut activations call
  `apply_effects_rt` instead of plain `apply_effects`, so portal-launched actions
  get `DESKTOP_STARTUP_ID`, hook env, backend launch env, `INSTANTWM_SOCKET` and
  record `PendingLaunch` context (native env-capture test).
- Process identity: Rust `startup/mod.rs` sets `INSTANTWM=1` and
  `INSTANTWM_BACKEND=x11|wayland-nested|wayland-drm` process-wide. Blood injects
  those exact pairs into child env via `process_identity_pairs` /
  `spawn_environment_pairs`; sessions carry the backend spelling through
  `Runtime.environment_backend` (nested vs DRM distinguished separately from the
  IPC `backend_name` string).
- Tests: VM full picked=1299 executed=880 passed=880 refused=419 (exit 2); full
  native release under Xvfb picked=1299 executed=1287 passed=1287 refused=12
  (exit 2); `blood check` ok; release build ok. Failing-before (temporary
  behavior-disable, source restored): conversion dropping pid/startup id fails
  2/2 VM pending-launch tests; dropping process identity fails 2/2 VM spawn-env
  tests; portal plain `apply_effects` fails the native portal-spawn test at the
  `XDG_ACTIVATION_TOKEN` assertion.
- Residual/UX: Wayland startup id only reaches the surface when the child
  presents its activation token before props are read; direct Wayland launches
  otherwise match by exact SO_PEERCRED pid (Rust also walks descendant process
  groups via `/proc/PID/stat`). Startup pool tokens (8 × 5 s) are minted with an
  empty launch id and expire after session startup; they still authorize
  xdg-activation, while XWayland startup ids come from `DESKTOP_STARTUP_ID`
  (`_NET_STARTUP_ID`) and Wayland adoption uses peer pid. `wayland_extra.c` was
  outside the edited owner set: activation consumption is observed in
  `wayland_core.c` via the host event-push hook, app-created tokens get expiry
  stamped lazily on first prune, and expired activations are silently ignored as
  the protocol permits. `INSTANTWM`/`INSTANTWM_BACKEND` are child-env only (the
  WM does not mutate its own `/proc` environment or D-Bus/systemd activation
  env like Rust's `set_var`). (Superseded by `wt/portalwire`: portal shortcut
  actions go through `apply_effects_rt`, whose `intercept_menu_spawns` routes
  chooser/draw requests to instantMENU/slop.) Hardware DRM paths remain
  TODO(hw).

**Size hints/aspect + floating snap wave update (branch `wt/hints`, 2026-12-24, base `65616cf`):**
M2 and M3 are implemented.
- M2: X11 `size_aspect_at` decodes `PAspect` into `WindowProps`/`Client`
  `min_aspect`/`max_aspect` (`backend/x11/x11_backend.blood`, `wm/manage.blood`);
  `SizeHints.constrain_with_aspect` + pure `constrain_aspect_size`
  (`core/types.blood`) enforce min/max/increments/aspect. Interactive hover
  `FloatDrag` free/aspect resize, title drag resizes (both axes, anchored
  opposite edges) and keyboard float resize apply them while unconstrained
  clients keep raw geometry; tiled tree resize keeps weight policy.
  `resize_selected_aspect` is a catalogued named action (112 entries; Blood
  extension for Rust `ButtonAction::ResizeSelectedAspect`) dispatching a
  hint/aspect-constrained resize of the selected float, validated by config
  binding lookup. Residual: nested Wayland `WmwlProps` has no aspect fields
  (xdg has no aspect hint); `runtime/client_messages.blood` refresh copies
  size hints/is_fixed_size and aspect fields live.
- M3: `snap_advance`/`change_snap` save free geometry, save/restore border
  across Maximized, restore saved rect on None, raise/configure (hints)/
  warp pointer/focus; `reset_snap` restores saved free geometry/border and
  raises, called before snapped resize/move (`float_resize_step`,
  `float_move_step`, hover FloatDrag begin, `title_start_move`,
  `resize_selected_aspect`); direct aspect drag resolves the free rect in
  `float_drag_begin` and resets snap/model border on first apply.
  `down_key`/`up_key` snap-cycle in Floating lenses via `snap_advance_state`
  and keep focus-stack cycling in tiling presentations (Rust `alt_tab_key`).
- Tests: `core/types_tests.blood`, `backend/x11/x11_backend_tests.blood`,
  `wm/floating_tests.blood`, `runtime/mouse_runtime_tests.blood`,
  `wm/actions_tests.blood`. Full VM: picked=1306, executed=891, refused=415,
  0 failures; full native release: picked=1306, executed=1294, refused=12,
  0 failures; release build ok. Failing-before (temporary behavior-disable,
  source restored by hash): M2/M3 VM filter picked=17 executed=17 passed=4
  failed=13; targeted native title tests picked=2 executed=2 passed=0
  failed=2.
- UX/sanity notes: Rust `SizeHints::constrain_size` has an inverted
  min-aspect condition (`min_aspect < h/w` with `h = w * min_aspect`) while
  `constrain_aspect_size` uses correct `w/h` math; Blood uses the
  `constrain_aspect_size` ratio in both paths. Rust `key_move` does not reset
  snap (Blood does per lifecycle); Rust `reset_snap` itself restores
  geometry/border/raise while warp/focus belong to `change_snap`/callers.
  Rust has no named snap action (`down_key`/`up_key` implicit snap in
  floating layouts is wired as-is).

**Menus/bar/actions wave update (branch `wt/menuptr`, 2026-12-24, base `e52784e`):**
Audit 2 M1, M9 and M11 are implemented; original rows below remain the
audit snapshot. M1: WM choosers stay external instantMENU sessions (Rust
architecture, pointer selection/dismissal owned by the presenter); the action
dispatcher now emits `instantwm-menu-request <action>` presenter requests
instead of `.Spawn` of nonexistent helper binaries, intercepted on key/bar/
IPC/`apply_effects_rt` paths (context-free `apply_effects` drops markers), and
the in-process bar-hosted tray menu gained `Menu.select_index` hover selection
(no focus/FocusWin change) plus press/release activation/cancel; while the
tray menu is open a press on a client dismisses it and is consumed so clicks
do not leak through (stricter than Rust X11/Wayland, flagged as UX question).
Window
properties keeps the Rust one-shot instantMENU action-list workflow (no
invented persistent editor). M9: status-text presses exit overview, placement
or named mode (returning reset effects) and are consumed before the i3bar
producer click/status button map, matching Rust `handle_status_text_click`;
default-mode clicks and tag/title cells are unchanged. M11: `draw_window`
action requests the interactive slop gesture (same path as key chord/bar
widget, IPC included) instead of re-emitting geometry; `toggle_bottom_bar`
honors `toggle`/`on`/`off` (+`true`/`1`/`false`/`0`) across monitors without
mutating `bar.show_bottom`; `set_mode`/`mode_toggle` validate mode names and
reject `placement` with Rust's `begin_tree_placement` error (named/overview/
default transitions clear overview/placement state); `parse_named_action_checked`
/`execute_named_checked` enforce Rust-style typed args (numeric
`inc_master_count`/`inc_gaps`/`dec_gaps`/`set_border`, `view_tag`, layout/
direction/toggle enums, `config_set` arity, `spawn`/`terminal_exec`) and
runtime validation (config, tag range) with IPC `RunAction` returning errors
and direct dispatch no-oping instead of zeroing. Tests: pure
`wm/actions_tests.blood`, `ui/menu_ui_tests.blood`, native runtime
`runtime/runtime_tests.blood` (M9), `runtime/mouse_runtime_tests.blood` (slop
+ reset helper), `ui/bar_runtime_tests.blood` (tray menu pointer hover/press/
release), `runtime/menu_process_tests.blood` (IPC/runtime intercept),
`ipc/ipc_server_tests.blood` (RunAction errors). Failing-before VM: targeted
five new action tests failed 5/5 on `e52784e`. Full VM: picked=1331,
executed=902, refused=429, 0 failures; full native release: picked=1331,
executed=1319, refused=12, 0 failures; `blood check` ok; release build ok. UX
questions/residual: Rust rejects `set_mode`/`mode_toggle placement` even though
`toggles::toggle_mode` has a placement branch (only `begin_tree_placement`
enters it) — matched and flagged; Rust `window_properties` is a one-shot
chooser, not a persistent editor; pointer selection for WM choosers belongs to
instantMENU; the bar tray menu is bar-hosted and consumes a client press to
dismiss it (no click leak; stricter than Rust X11/Wayland and flagged);
portal-shortcut actions now go through `apply_effects_rt` (chooser/draw
markers are intercepted; superseded by `wt/portalwire`).

**Input configuration apply wave update (branch `wt/inputapply`, 2026-12-25, base `4eb4e1c`, Blood 0.0.22):**
Audit 2 M12's input-apply half is implemented; the wire format remains JSON
rather than bincode.
- Backend seam: `Backend.apply_input_config(patches)` default no-op
  (`runtime/backend.blood`). Nested `WaylandBackend` resolves `scroll_factor`
  (`type:pointer` → `type:touchpad` → `*`, host 1000x clamp) and calls
  `WlHost.set_scroll_factor` (`wayland_scroll_factor_x10000`/
  `wayland_apply_input_config` in `backend/wayland/wayland_backend.blood`). DRM
  `WaylandDrmBackend` calls `drm_apply_input_config` on every apply, querying
  the live `WlHost.drm_input_devices` list and pushing tap/natural-scroll/
  accel-profile/pointer-accel/left-handed via `WlHost.drm_input_config`; pure
  `drm_plan_input_configs` covers the host arguments and a refreshed device
  list. Fixed `drm_resolve_device_patch` fallback to `InputCfgPatch.new()`
  (Rust `InputConfig::default()` enables tap). X11 keeps the no-op default
  because Rust X11 never consumes its input-config work bit; no XInput
  behavior was invented.
- Live wiring: `runtime/input_apply.blood` fingerprints the sorted `[input.*]`
  map (all fields); `Runtime.input_config_fp` is seeded at construction and
  `tick_input_config` pushes only on change from the runtime loop. `run_session`
  calls `session_apply_input_config` once at startup (old nested scroll/DRM
  startup calls removed) and the first tick is a no-op. IPC `Input` commands,
  `Config Set`/`SetMany`, reload and `PersistConfig Set input.*` all flow
  through the same config state → tick apply; `ConfigEffect.Input` keeps its
  validation/storage semantics and emits no immediate `Effect`.
- Verification: `blood check` ok; full VM picked=1498 executed=979 passed=979
  refused=519 0 failures; full native release under Xvfb picked=1498
  executed=1486 passed=1486 refused=12 0 failures; release build ok.
  Failing-before (temporary disable of the tick/session apply calls, sources
  restored; log `/home/benjamin/stuff/.tmp/inputapply-failing-before.log`):
  filtered native run picked=30 executed=30 passed=27 failed=3 — IPC
  Input/Config Set, config reload and startup-apply tests failed at the backend
  call count assertion (`0 != 1`).
- UX/residuals (details in `docs/audits/QA-FINDINGS-INPUT.md`): X11 input commands
  remain config-only (Rust parity; UX question whether a future wave should add
  optional XI2 apply); DRM/libinput hardware verification TODO(hw); C host
  hotplug applies the last stored cfg until the next Blood reapply; nested host
  scroll factor has no query API (pure encoding + handle-return tested);
  `map_to_output` touch mapping/transform semantics are wired (selector
  precedence + output rect/transform/scale + live refresh; hardware
  verification TODO(hw));
  `PersistInput` remains disk-only until reload; live apply lands on the next
  runtime tick.

**Pointer warp / gestures / hot corners wave update (branch `wt/input2`, 2026-12-24, base `3389444`, Blood 0.0.22):**
Audit 2 M8 is implemented; original rows below remain the audit snapshot.
- Warp policy (`wm/warp.blood`): pure `clamp_into` (10 px `WARP_INTO_PADDING`, exact Rust `>` right/bottom comparison), `warp_target_for_monitor` (skip when pointer already on target monitor; unknown counts off-monitor), `warp_target_for_client` (skip inside border-aware total rect or on the owning monitor's bar; unknown/None never warps), `warp_target_for_snap`, `warp_corner_for_edges`. `key_monitor`/`focus_mon`, IPC `monitor switch/next/prev`, `warp_focus`, `follow_mon`, keyboard float move/resize, snap (`change_snap` warp uses the unresolved target rect centre) and title-drag clamping/corner anchors use these; backend `Effect.WarpPointer` unchanged. `CoreState.pointer_pos` caches the last motion/button/backend pointer sample. Title drag right-click warps to BottomRight; Super+right client drag keeps its old live-anchor geometry (no corner warp) to preserve native X11 grab tests — flagged residual below.
- Sidebar (`wm/gestures.blood`, `wm/hover.blood`): `right_sidebar_rect` (50 px strip, top bar+60 guard, above visible bottom bar), `sidebar_target_at` (height/30 threshold), bottom-bar target/region (`bottom_bar_target_at`, `button_region_at` with Rust `PointerRegion`), sidebar volume swipe state machine (`SidebarDrag.update` consumes whole thresholds, emits one `ins assist volume +/-` spawn per step, cancels if owning monitor disappears), hover `HoverOffer.Sidebar` vertical-adjust cursor (`CURSOR_SB_V`) on exposed desktop, release restores/clears offer.
- Bottom bar: default `bottom_bar_drag` binding now runs the Rust gesture state machine (`BottomBarDrag.update` latches left/right/up once at width/30 threshold; release fires exactly one action: ScrollLeft/ScrollRight/ToggleOverview or click `ins launch` / hold `ins settings --gui` at >=400 ms using `rt.now_ms` with u32-wrap elapsed), pointer capture/cursor projection (grab -> horizontal/vertical adjust), wrong-button release retained, monitor removal cancels. Bar painting remains the qares background+handle pill.
- Hot corners (`wm/hot_corner.blood`): top-right 20x4 activation / 40x30 keep zones per monitor, latch fires once per entry, re-arms on leaving keep or monitor jump without double firing, active pointer captures only re-arm; trigger toggles default edge scratchpad on the corner monitor (selects/focuses there, no pointer warp, hidden/visible/pending hide reverse; no-op when no edge scratchpad exists or overview active).
- Tests: new `runtime/input_gesture_tests.blood` (16 pure VM + 9 native runtime pointer-sequence tests) plus `clamp_into`/title drag expectation updates in `runtime/mouse_runtime_tests.blood`. Failing-before: pre-change code had no `wm/warp.blood`, `wm/gestures.blood`, `wm/hot_corner.blood`; the new pure runtime tests could not compile against base (unbound warp/gesture/hot-corner symbols), and a temporary behavior-disable (monitor-warp skip, sidebar/bottom-bar begin, hot-corner trigger) left `runtime/input_gesture_tests.blood` VM at executed=16 passed=14 failed=2 refused=9 and native at executed=17 passed=14 failed=3 refused=8 (two crude disabled begin tests refused on mutable-parameter checks, the rest real failures). Pre-fix full native also caught the old title-drag clamp expectation; those two existing tests were updated to Rust's 10 px inset anchor. Final verification (clean shared-store runs): `blood check` ok; full VM picked=1418 executed=951 passed=951 refused=467 0 failures; full native release under Xvfb picked=1418 executed=1406 passed=1406 refused=12 0 failures; release build ok.
- UX/sanity questions: (1) Rust `clamp_into` compares `>` against `right()/bottom()` so a point exactly on the exclusive edge counts as inside; matched and flagged. (2) Hot corners are hardcoded to the top-right (no Rust config keys), overlap the top bar's top 4 px, fire on any motion including over the bar, and do nothing if no edge scratchpad exists; matched. (3) Rust Warp-on-snap is unconditional even if the cursor is already inside the target and uses the pre-size-hint rect centre; matched for `change_snap`. (4) `warp_cursor_to_client` skips when the pointer's y lies in the owning client monitor's bar band even when the pointer is on another output; matched. (5) Bottom-bar sub-actions are fixed to Rust's compiled defaults (Blood's `[[buttons]]` only names `bottom_bar_drag`, no nested-action syntax in Rust either); hold threshold 400 ms is a magic constant with no visual feedback. (6) Hot-corner motion returns early after a trigger (X11-like; clears offer/restores cursor) instead of Wayland's same-sample re-hit-test; flagged platform divergence in the unified runtime. (7) Sidebar release hover target is suppressed when a client is under the pointer (Wayland path; X11 Rust passes the target regardless). (8) Super+right client drag does not warp to the resize corner (Rust does); kept old geometry because `backend/x11/x11_backend_tests.blood` owns/asserts the live-anchor drag.

Notable environment facts at `d582511`:

- **DRM/KMS hardware paths remain TODO(hw).** `backend/drm/wayland_drm.blood` ports the
  seat, libinput, GBM/EGL, atomic-flip and VT policy, but every hardware path
  is marked TODO(hw) (`backend/drm/wayland_drm.blood:40-50`) and only pure functions are
  unit-tested on this machine.
- **XWayland is now implemented in the Wayland host** (`wayland_xwayland.c`,
  `backend/x11/xwayland.blood`; `wayland_core.c:354` advertises
  `xwayland-shell-v1`). Documented limits (`wayland_host.h:695-704`): no
  `zwp_xwayland_keyboard_grab_manager_v1`, no X11↔Wayland DnD, text-only eager
  clipboard (no INCR), no XI2/tablet/touch forwarding, `-ac` with no Xauthority,
  `WM_TAKE_FOCUS` not sent. The earlier missing-XWayland claim is superseded by the
  Audit 2 row below.

---

## Module parity table (worst first)

Status legend: **MISSING** = no implementation; **PARTIAL** = implementation
exists but a named behaviour is absent or a stub; **PORTED** = every behaviour
of the Rust module was found in Blood.

| Rust module (lines) | Blood file(s) (lines) | Status | Missing items / evidence |
|---|---|:--:|---|
| `backend/wayland/{compositor/xwayland.rs,session/xwayland.rs}` (2,049) | `backend/x11/xwayland.blood`, `wayland_xwayland.c` | **PARTIAL** | **Audit 2:** XWayland is implemented in the Wayland host: display reservation, XWM over xcb, `xwayland-shell-v1` (`wayland_core.c:354`), WM_STATE/`_NET_WM_STATE` policy (`backend/x11/xwayland.blood:118-280`). **`wt/xwlroot` update:** the nested XWayland root now publishes `_NET_SUPPORTING_WM_CHECK`+`_NET_WM_NAME`, `_NET_SUPPORTED`, desktop names/viewport/geometry/number/current, workarea, client list, active window and per-client `_NET_WM_DESKTOP`/`_NET_CLIENT_INFO`/`_NET_WM_STATE`/`WM_STATE`, synced via `Backend.sync_ewmh`/`wmwl_xwl_sync_ewmh` and root `_NET_CURRENT_DESKTOP`/`_NET_WM_DESKTOP`/`_NET_ACTIVE_WINDOW`/`_NET_WM_STATE` ClientMessages; `xterm -fullscreen` works (native tests). Documented limits (`wayland_host.h:754-764`): no `zwp_xwayland_keyboard_grab_manager_v1`, no X11↔Wayland DnD, text-only eager clipboard (no INCR), no XI2/tablet/touch forwarding, `-ac` without Xauthority. **`wt/qares`:** `WM_TAKE_FOCUS` is now delivered on focus to XWayland clients advertising it in `WM_PROTOCOLS` (`xwl_send_take_focus`, native test). |
| `backend/wayland/compositor/protocols/{ext_workspace,foreign_toplevel,output_management/,output_power}.rs` (2,941) | `wayland_toplevel_ext.c`, `wayland_output_ext.c` | **PARTIAL** (`wt/monitors`) | **Audit 2:** foreign-toplevel list (`wayland_toplevel_ext.c:318-319`), output-management and output-power globals are advertised; `ext_workspace_v1` is still absent. **`wt/monitors` update:** output management is wired to the WM: `wmwl_apply_output_config` applies nested resolution/refresh/scale/transform/position/enable and updates bound `wl_output`/xdg-output/head state, `WaylandBackend.outputs()` reports transform/scale/refresh and active state; `WaylandBackend`/`WaylandDrmBackend.apply_monitor_config` now project policy (DRM enable/disable/lid via existing host path; DRM modeset positions/transform/scale TODO(hw)). |
| `backend/wayland/compositor/window/animations/` (3,892) | `runtime/animation.blood` | **PARTIAL** (`wt/anim2`) | **`wt/anim2` update:** the backend-neutral runtime queue drives `SetBorder` + `Configure` frames with Rust border-width interpolation and ported `SurfaceAnchor`/framed-geometry math on every backend (spawn, tag-slide, decorative show, snap/fullscreen/floating interactions; final frames exact; visibility carries displayed border). Rust has no opacity/scale animation (alpha-modifier is protocol state). Residual: Smithay committed-size far-anchor placement, offscreen-resize configure timing and `WindowGeometrySync` ack bookkeeping live inside the host; Blood's Wayland host applies configured size/border immediately and still sends per-size xdg configures each frame. |
| `backend/wayland/input/{touch.rs,tablet*,pointer/gestures,pointer/constraints.rs,pointer/virtual_pointer.rs}` (1,119+) | `wayland_input_ext.c`, `wayland_touch.c`, `wayland_gestures.c`, `wayland_tablet.c`, `wayland_text_input.c`, `backend/drm/wayland_drm.blood` | **PARTIAL** | **Update (wt/wlinput + wt/protocols):** pointer constraints, relative pointer, warp, shortcuts-inhibit, virtual keyboard/pointer remain. Touch is now delivered: seat touch capability is advertised from the parent/DRM/test path, `wl_touch` down/motion/up/frame/cancel + v6 shape/orientation forward with per-contact surface focus, clients without `wl_touch` get pointer-button emulation, `WM_EVENT_TOUCH_*` focuses the touched window, and DRM libinput touch feeds the same senders (down/motion/up/cancel/frame all reach clients). Pointer gestures serve swipe/pinch/hold objects and bind/forward the parent manager; tablet-v2 serves the full manager/seat/tablet/tool/pad/group/ring/strip/dial object tree with descriptors and event families plus parent binding and host-injected paths; text-input-v3 + input-method-v2 implement focus/enable/commit/preedit/commit-string/delete/serial/state, keyboard grab, popup rectangle/role, and input-method popup surfaces are now sized, positioned at the focused text input origin + text_input_rectangle, composited in the popup layer while active, hidden on deactivate/focus loss and repositioned with the parent (native pixel test). **`wt/wltouch` update:** WM touch drag/gesture capture is wired through deferred host touch events + the `WaylandInputPolicy` layer (`Backend.touch_pending`/`touch_verdict`, `WlInputHost` C bridge): bar cells, border ring drag/resize, overview cards, sidebar/bottom-bar/root and layer/popup/lock routing, one WM gesture owner with multi-touch native fallthrough, pseudo pointer motion/release transport (251 up, 252 cancel/254 drag cancel), pending/captured cancel and surface-destroy/session-lock cancellation, while clients keep normal `wl_touch` or pointer-button emulation when not claimed. DRM/libinput tablet tool/pad translation is wired into `wayland_tablet.c` (tool/pad descriptors, type/caps mapping, layout-confined axes, proximity/tip/buttons/frame, pad enter/button/ring/strip/mode, device removal; parent forwarding carries pad group buttons/modes and flushes pending proximity). Pure policy tests (`backend/wayland/wayland_touch_tests.blood`, `backend/wayland/tablet_policy.blood`) and native headless hooks (`wmwl_test_touch_wm`, `wmwl_test_tablet_drm`) cover claim vs delivery, drag/cancel/release and tablet events. Residuals: hardware tablet verification TODO(hw); installed libinput has no dial getter so pad dial remains host-injected only; parent tablet surface-local coordinates assume an unscaled host output; `[[tablet_buttons]]` action dispatch from libinput pad buttons not wired; touch release-time focus policy remains an open UX question (kept aligned with press-time/bar-click behavior); touchpad hints absent (no standard XML found; pointer-gestures covers gestures). **`wt/proto4`:** pointer constraints now defer `locked`/`confined` until focus/pointer enter + region containment, double-buffer non-NULL `set_region` on commit, mark oneshot constraints defunct and emit `unlocked`/`unconfined` on deactivation/surface destroy; shortcuts inhibitor emits `active` on creation (no `inactive` trigger without recovery flow, single seat ignores `seat`). `set_region(NULL)` immediate-clear compatibility and menu/overview inhibit UX question documented in docs/architecture/PROTOCOLS.md. Updates: full VM picked=1458 executed=960 passed=960 refused=498 0 failures; full native release under Xvfb picked=1458 executed=1446 passed=1446 refused=12 0 failures; release build ok; failing-before behavior-disable evidence in QA-FINDINGS-WL2. |
| `backend/wayland/wallpaper.rs` (372) | `services/wallpaper.blood`, `services/wallpaper_tests.blood` | **PORTED** (`wt/wallpaper`) | **`wt/wallpaper` update:** pure `WallpaperModel` + host `WallpaperProcess` replace the dead `wallpaper_argv` path. A single pending latest path coalesces rapid requests (including requests arriving during an in-flight launch); only the runtime tick launches `swaybg -i <path> -m fill`; replacement spawns the new helper then kills/reaps only the owned old child (failed spawn keeps old alive); exits are polled with `try_wait` each tick, failures warn `wallpaper helper exited with ...`, unknown pids are ignored; shutdown does a 1 s bounded TERM wait -> `shutdown_tick` timeout warning -> forced owned-group kill/reap; missing swaybg logs `failed to launch wallpaper` and stays usable. IPC `Wallpaper` routes through `wallpaper_argv` (fixes old `swaybg -i -m fill <path>` order) and `intercept_wallpaper_spawns` in `apply_effects_rt`; run-loop shutdown and `Runtime.close` stop/reap the helper. X11 keeps direct detached `feh --bg-fill` matching Rust's external setter. No Rust config field or named action exists, so none added. Tests: 6 VM model/argv tests + 8 native fake-swaybg tests (coalesce, replace owned-only + unrelated survives, failed spawn keeps old, exit warning/no-warning, missing helper recovery, IPC integration, cooperative + stubborn timeout shutdown, X11 passthrough). UX/residual: X11 detached spawn has no async reaper (unlike Rust `reap_child_async`), so a short-lived `feh` can linger as a zombie until WM exit; shutdown uses graceful TERM before the 1 s bound instead of Rust's immediate SIGKILL. |
| `logging.rs` (59) | `logging.blood` 90, `logging_tests.blood` | **IMPLEMENTED (core)** | `INSTANTWM_LOG=off|error|warn|info|debug|trace` parsing, default `Warn`, level gating and `instantwm [LEVEL]: message` stderr format ported with VM tests; `log_error` wired in `main.blood` (unknown backend), `session.blood` (display/WM/IPC startup failures) and `config_load.blood` (loaded config errors). Residual: a few low-level `Stdio.eprintln` sites (menu presenter spawn failure, child launch failure) are not migrated because they hold `std.sys.Stdio` without `std.sys.Host`; `ctl` CLI error output intentionally prints raw messages. |
| `shortcuts/` (2,982) | `services/portal.blood` 668, `services/portal_backend.blood` 1,434, `services/portal_store.blood` 307, `services/portal_prompt.blood` 255, `services/portal_prompt_runtime.blood` 511 | **FIXED (backend + input/grabs/menu hooks + visual prompt)** | **`wt/portal` update:** the Rust portal backend is ported: `org.freedesktop.impl.portal.desktop.instantwm` runs on a dedicated D-Bus connection opened by `DbusRuntime.connect` (`services/dbus_runtime.blood`, tolerant of missing bus/name conflict), claims the name with `DO_NOT_QUEUE` and no replacement/allow-replacement, and exports `/org/freedesktop/portal/desktop` with `org.freedesktop.impl.portal.GlobalShortcuts` (`create_session`/`bind_shortcuts`/`list_shortcuts`/`configure_shortcuts`, `version=2`) plus Session (`org.freedesktop.impl.portal.Session`, `version=1`, `Close`) and Request (`org.freedesktop.impl.portal.Request`, `Close`) objects. Only the unique owner of `org.freedesktop.portal.Desktop` is authorized; its `NameOwnerChanged` drops stale sessions/pending prompts. Bind validation mirrors `parse_shortcuts` (max 64, id/description/preferred bounds, duplicate ids, strict XDG/Rust trigger grammar rejecting modifiers, reserved recovery/VT chords and unsupported mods) and reuses `portal_reserved_config` (global+desktop keybinds), `portal_parse_trigger`/`portal_trigger_text` and the store (`services/portal_store.blood`: `$XDG_STATE_HOME`/`~/.local/state` `instantwm/global-shortcuts.toml`, Rust-compatible `[[apps."id"]]` TOML, 0600 durable atomic write, 1 MiB limit, generation ordering, empty app ids unshared). Reserved, cross-session or duplicate triggers are withdrawn by the headless approval policy; remembered matching grants bind silently; `ConfigureShortcuts` and config reload (`portal_backend_sync`) rebind/withdraw and emit `ShortcutsChanged`; `Activated`/`Deactivated` pair physical keys with repeat suppression and last-key release via `portal_backend_press`/`release` and `portal_backend_triggers`. Client-portal activations now queue in `DbusRuntime.pending_shortcut_actions` and `runtime/loop.blood` dispatches them through `apply_effects_rt` (launch metadata `DESKTOP_STARTUP_ID`/pending launches), not plain `apply_effects`. Pure `services/portal_prompt.blood` implements the approval/edit/cancel state machine. **`wt/portalwire` update:** key delivery, grabs and menu interception are now wired. `Backend.sync_portal_triggers(triggers: Vec<(u16,u32)>)` is a default no-op method (`runtime/backend.blood`); `X11Backend` overrides it with a separate `portal_grabs` `GrabState` plus fixed-capacity `portal_triggers` `Copy` cell. Pure `portal_grab_plan` resolves normalized keysyms against column 0 of the current X keymap × lock variants across every producing keycode (deduped), and `x11_reinstall_portal_grabs` ungrabs the previous portal set before install/removal, honoring `GRAB_KEY_CAP`/`WARN_SLOT_GRAB_CAP`; `grab_bindings` refreshes portal grabs from the stored trigger list so MappingNotify/keymap/lock changes and config reloads re-resolve keycodes. Runtime `sync_portal_trigger_grabs` fingerprints `portal_backend_triggers` in `tick_dbus` (BindShortcuts/ConfigureShortcuts/Close/frontend-loss/withdraw), `tick_reload_and_theme` (reload plus live reserved-config sync for `Config Set`/actions calling `portal_backend_sync`), `run_initial_setup`, and loop shutdown (`sync_portal_triggers([])` + flush). Granted X11 chords are grabbed on root, reach `event_key_press` -> `portal_backend_press` -> Activated/Deactivated, are consumed with no client delivery, and the grab is released on Close/withdraw. Wayland/DRM keep the no-op default: host key policy defers every key to the runtime and the portal branch keeps `consumed = true`, so client press/release are withheld (native test verifies unchanged client count while signals arrive). Portal activations reach `apply_effects_rt` with `intercept_menu_spawns`, so portal-bound `layout_menu`/`window_menu`/`window_properties`/`draw_window` reach the same instantMENU/draw interception as key/bar/IPC paths (native fake-instantmenu test). **`wt/portalprompt` update:** `services/portal_prompt_runtime.blood` ports Rust `src/shortcuts/ui.rs` presentation over the single `Runtime.menu_process` session: pure builders mirror Rust `clean` (drop controls/braces, bounded), approval list markup (app blue heading, explanation, Permission, Allow/Cancel, Bindings heading, one `<desc>: <trigger>`/`Disabled` row per shortcut with keyboard/keyboardoff icons, empty-request heading), conflict error menu (`Resolve conflicting bindings before allowing` / `Back to shortcuts`), binding save error menu (`Binding could not be saved` / `Try again`), and instantMENU options/argv (`--border-width 4 --position center --insensitive`, `--reject-no-match` outside the editor, `--placeholder` cleaned prompt, `--width auto`, roomy `--line-height auto` for ≤10 rows, `--lines` clamped 1..14, and `--input-only --initial-text` with no `--reject-no-match` for the editor). `portal_prompt_tick` (wired after `tick_dbus` in `runtime/loop.blood`, with `MENU_POLL_NS` while open) queues pending `BindShortcuts`/`ConfigureShortcuts` requests behind any open WM/tray menu, presents one prompt at a time, drives Allow/Cancel/Edit/conflict/error answers through `portal_backend_prompt_step`/`portal_backend_prompt_view`/`portal_backend_prompt_auto_allow`/`portal_backend_prompt_fail`, resolves with response 0 (commit + `ShortcutsChanged`, Request closed), response 1 (cancel/dismiss), or response 2 (error helper), and cancels/dismisses the menu on `Request.Close`/session close/frontend loss. `MenuProcess.start_portal`/`poll_portal` keep portal prompts serialized with WM choosers/tray menus in the same `menu_process`: a WM chooser request while a prompt is active is refused, and a portal prompt arriving while a chooser is open waits until it closes. Production sessions default to the visual prompt when a display (`DISPLAY` or `WAYLAND_DISPLAY`) and `instantmenu` on `PATH` are available (`DbusRuntime.connect` via `portal_prompt_default_interactive`); headless/no-display/no-presenter sessions, explicit `PortalBackend.interactive = false`, and spawn failures/missing binaries fall back to the deterministic headless auto-withdraw/auto-grant policy so portal requests never hang. Tests: pure markup/argv/line/room/mode contracts + native fake-instantmenu tests covering approval argv/stdin + Allow (`ShortcutsChanged`/Activated), Cancel response 1, edit flow with invalid-input retry (`--input-only --initial-text` preserving previous text), conflict error menu, `ConfigureShortcuts` holding/cancel/allow, `Request.Close` dismissal/reap, missing-binary fallback, explicit headless no-spawn, WM-menu queueing/concurrent chooser refusal, and error response 2. **Residual/UX:** default interaction changed from Blood's previous headless auto-grant to Rust-style blocking instantMENU approval/conflict editor whenever a presenter and display are available; flagged as a UX question for user confirmation whether prompt should remain the production default or headless auto-grant should stay/opt-in, and whether the prompt should preempt vs queue behind open WM/tray menus. Empty/EOF output on the approval/conflict/error menus cancels; empty input in the `--input-only` editor disables the binding (matching Rust's "empty disables") but a non-zero/Esc editor dismissal is not distinguished from an empty submit because the shared menu process completes on EOF without exposing child exit status. No 300 s dialog deadline (the WM event loop stays responsive; Request.Close cancels the menu). Interactive BindShortcuts Request.Close/Allow and remembered grants remain native-tested (`portal backend remembers grants and interactive Request.Close cancels`). Minor residual: an unavailable keysym or contested X11 grab is skipped rather than notifying the backend to reject/withdraw the grant (Rust `Shortcuts::reject_trigger`). Tests added: pure `portal_grab_plan`/`PortalTriggerList`/`portal_trigger_fingerprint`; native X11 private-bus + xev + xdotool grant/Activated/Deactivated/client-unseen/withdraw/close grab release; native Wayland portal key-policy suppression; native runtime portal menu/draw interception; native config reload/Config Set reserved sync. Validation (`wt/portalwire`): `blood check` ok; full VM picked=1400 executed=938 refused=462 0 failures; full native release under Xvfb picked=1400 executed=1388 refused=12 0 failures; release build ok. Failing-before (temporary behavior-disable, source restored): no-op `X11Backend.sync_portal_triggers` -> X11 native test failed at the Activated wait; disabled reserved-config sync in `tick_reload_and_theme` -> config reload/Config Set test failed; removing `apply_effects_rt` menu interception -> portal menu test failed spawning `instantwm-menu-request`. Validation (`wt/portalprompt`): `blood check` ok; targeted `portal prompt` native `--release` picked=13 executed=13 passed=13 0 failures; full VM picked=1542 executed=990 passed=990 refused=552 0 failures (exit 2); full native release under Xvfb picked=1542 executed=1530 passed=1530 refused=12 0 failures (exit 2); release build ok; UX sanity gate nested Wayland rig (foot + weston-terminal alive, 1600x900 screenshot 93 KB, only expected EGL/ZINK warnings). Failing-before (temporary presenter-disable, source restored, log `/home/benjamin/stuff/.tmp/portalprompt-failing-before.log`): interactive Allow test timed out with response `999 != 0` (no UI presenter).
| `backend/x11/` (13,034) | `backend/x11/x11.blood` 646, `backend/x11/x11_backend.blood` 2,571, `x11_*.c` | **PARTIAL** | **Update (`wt/ewmh`):** EWMH/ICCCM property surface, visibility transactions, `WM_TAKE_FOCUS`, focus-aware border schemes and X11 session environment are implemented: `x11_ewmh_setup`/`x11_write_ewmh`/`sync_ewmh` (`backend/x11/x11_backend.blood`), `sync_modal_atom`, `set_client_state`, `send_take_focus`, Rust-style ordered server-grab offscreen parking plus suppressed Map/UnmapNotify (`x11_window.c` `wm_apply_visibility`/`wm_map_client`/`wm_unmap_client`), and `session_env_plan`/`export_x11_session_env` (`session.blood`, `x11_core.c`). Root props: `_NET_SUPPORTED`, `_NET_SUPPORTING_WM_CHECK`+`_NET_WM_NAME`, `_NET_NUMBER_OF_DESKTOPS`, `_NET_CURRENT_DESKTOP`, `_NET_DESKTOP_NAMES`, `_NET_DESKTOP_VIEWPORT`, `_NET_DESKTOP_GEOMETRY`, `_NET_WORKAREA`, `_NET_CLIENT_LIST`, `_NET_ACTIVE_WINDOW`. Per-client: `_NET_WM_DESKTOP`, `_NET_CLIENT_INFO` (write + adoption restore), `WM_STATE` Normal/Iconic/Withdrawn, `_NET_WM_STATE` modal/fullscreen/maximized atom updates, `WM_TAKE_FOCUS`. Deduped snapshot sync runs after events and per tick; RandR apply/XEmbed start remain. **`wt/monitors` update:** X11 lid policy (`LidOutputPolicy`, UPower probe, suppression/saved-CRTC restore, RandRChanged transition), mirror cloning/crop/disable (`mirror_of`), refresh-aware mode selection and `_VARIABLE_REFRESH` VRR property writes (`monitor_apply_requests`/`monitor_vrr_requests`) are implemented; planned scale stays data at CRTC scale 1.0 like Rust X11. Rust itself does not implement `_NET_CLOSE_WINDOW`, `_NET_WM_STRUT` or `_NET_CLIENT_LIST_STACKING`, so those remain absent. **`wt/qares`:** `_NET_WM_MOVERESIZE` (CSD move/resize edge grips) is interned/decoded and dispatched to runtime move/resize drags; root/bar and active-grab cursors share one themed libxcb-cursor cache on the xcb connection (`wm_cursor_for_shape`, `x11_input.c`/`x11_window.c`). **`wt/advx2`:** adversarial X11 hardening: `ManagedWins` cap 128 -> 1024 + warn-once (130-window ConfigureRequest test), `PendingUnmaps` cap 32 -> 256 + two-notify retirement + destroy/withdraw/map cleanup (34-window hide/destroy storm), Rust `CloseGraceful` XKillClient fallback under grab for known delete-less protocols (never kills missing/unreadable), `sane_floating_spawn_rect` port with `WindowProps.position_explicit` (USPosition/PPosition; automatic centering, explicit clamp/center/anchor), and incremental EWMH cache (`_NET_CLIENT_INFO`/`_NET_WM_DESKTOP` per-client + root groups; 100-window single-client change 2 round trips vs 208 baseline, 2698 ms settle; invalidated on destroy/withdraw/map). Residual: pre-map ABOVE/BELOW intentionally ignored like Rust native X11 (UX question), SizeHints.constrain hint sanitization landed in `core/types.blood`, O(N²) layout/animation scaling beyond EWMH writes. |
| `backend/wayland/` core: compositor, render, input, runtime, bar (44,097) | `backend/wayland/wayland.blood` 1,806, `backend/wayland/wayland_backend.blood` 252, `backend/drm/wayland_drm.blood` 1,356, host `wayland_*.c` | **PARTIAL** | **Update (wt/wlinput + wt/protocols):** touch, pointer gestures, tablet-v2 (parent/host path), text-input-v3 + input-method-v2 state machine and input-method popup compositing/positioning landed with native roundtrip/pixel tests. Present additionally: XWayland, clipboard/primary/DnD, popup grabs, layer-shell exclusive zones, idle inhibit/notify, session lock, screencopy, dmabuf + explicit sync, presentation, viewporter, single-pixel/alpha/content-type/fifo/commit-timing/tearing, xdg-activation, cursor-shape, fractional-scale, xdg-dialog/foreign, pointer constraints/relative/warp/shortcuts-inhibit/virtual input, foreign-toplevel, output manager/power, ext-workspace, transient-seat. **wt/protocols:** wlr-gamma-control (`wayland_gamma.c`; live output-resource validation, exclusive state + GLES2 shader LUT, late-client exclusivity test, hardware KMS gamma TODO(hw)); ext-image-copy-capture + ext-image-capture-source (`wayland_image_capture.c`; output + foreign-toplevel shm/dmabuf frames with readback/constraint/stopped paths, real xcursor-theme cursor export and paint_cursors compositing, live pointer-cursor enter/leave/position/hotspot events; full-buffer damage only; `wt/protocols2` adds dmabuf constraints + EGLImage/FBO frame writes, live cursor events, theme pixels and headless shm/theme/dmabuf pixel tests); wp_drm_lease (`wayland_drm_lease.c` + `wayland_drm.c`; device/empty-list handshake, request validation/denial/release plus wrong-device/duplicate-connector error tests; hardware lease fd/output handover TODO(hw)); wp_security_context (`wayland_security_context.c`; listener accept into wl_display, metadata handshake, expanded privileged-global filter including layer-shell/xdg-output/idle-notify/xdg-foreign, sandbox metadata query APIs `wmwl_security_context_client_meta`/`wmwl_security_context_window_meta` with tests; `wt/secicon` wires query APIs into `WaylandBackend.read_props` → `WindowProps`/`Client.sandbox` and explicit `Rule.matches_meta` sandbox matchers); `wt/protocols2`: input-method popup rectangle-update/null-commit tests; touchpad hints re-checked absent upstream. **`wt/secicon`:** xdg-toplevel-icon applied pixels flow through `read_props` into `Client`/bar title cells (`paint_snapshot_with_icons` scales to bar height, emits `PaintList.Blit`, title-text fallback; property notify dirties/re-renders the bar; native headless pixel test); security metadata adoption/rule matching has pure/native tests. Remaining: WM touch gesture capture, tablet-v2 DRM/libinput wiring, touchpad hints (no standard XML found), alt-tab/window-list rendering lives in external instantmenu, config TOML parser now parses sandbox matcher keys (`53be62f`); **`wt/monitors`:** output-management wired to `apply_monitor_config` for nested Wayland (mode/refresh/scale/transform/position/enable reflected in host and `outputs()`) and DRM enable/disable/lid with hardware mode/position/transform/scale TODO(hw); server-side decorations absent (xdg-decoration always client-side); client cursor surfaces remain ignored (`wayland_host.h:676-704`); **`wt/wlrender`:** nested renderer projects output scale/transform and buffer transforms (all 8 `wl_surface.buffer_transform` values rotate/swap content, non-square logical sizes); client cursor surfaces still TODO (`wayland_input.c pointer_set_cursor` + a cursor binding table are outside the owned files); **`wt/cursor`:** `wl_pointer.set_cursor` client cursor surfaces landed (serial/focus/role validation, null hide, hotspot clamp, buffer_scale/transform, commit timing, destroy/disconnect fallback, overlay via output projection + premultiplied ARGB, host_cursor_rgba/cursor-session/paint_cursors export; attach x/y hotspot decrement and cursor subsurface trees landed on `wt/proto5`, dmabuf cursor export on `wt/capcursor`; residual logical snapshot scale in captures, WM shape vs client cursor precedence — see PARITY wave notes); output captures stay in raw mode-oriented framebuffer pixels (`screencopy`/image-capture use h->width x h->height; image-capture transform event still sends normal); `xdg-output` logical size still raw; Wayland wallpaper helper lifecycle is runtime-managed (`services/wallpaper.blood`, `wt/wallpaper`); animations. **`wt/qares`:** XWayland `WM_TAKE_FOCUS` delivered on focus to advertising clients (`xwl_focus_win`). **`wt/anim2`:** spawn/tag-slide/layout-preview geometry plus border-width interpolation/anchors are driven by the runtime queue via per-frame `SetBorder`+`Configure`; Rust has no native opacity/scale animation (alpha-modifier is protocol state). **`wt/hostwire`:** Wayland/DRM `read_props` shares launch metadata (Wayland SO_PEERCRED pid / XWayland `_NET_WM_PID`, `_NET_STARTUP_ID`) plus sandbox/icon queries; xdg-activation token mint seam (`XDG_ACTIVATION_TOKEN` spawn env, 5 s single-use tokens); spawn env carries `INSTANTWM=1`/`INSTANTWM_BACKEND`; portal shortcuts spawn with launch metadata; config TOML sandbox keys wired. **`wt/proto4`:** Wayland semantic residuals fixed (buffer transform logical size, viewport validation, positioner overflow, popup topmost error, layer set_layer buffering, pointer constraint state machine, activation already_used, shortcuts active event); xdg-shell v5 / layer-shell v4 global bumps applied in `wayland_core.c`. |
| `ipc/` (4,107) + `bin/` (1,561) | `ipc/ipc.blood` 837, `ipc/ipc_server.blood` 2,081, `ipc/ctl.blood` 900, `ctl/` 35 | **PARTIAL** | **`wt/focus` update:** `Window Focus` uses `activate_client_state`, `Window Resize` transfer resolves source focus, `Monitor Switch/Next/Prev` use `select_monitor_focus`, `TagWindow`/scratchpad show/restore use focus-resolving wrappers. Types complete; wire is JSON, not Rust bincode (`ipc/ipc.blood:8-16`). **Audit 2 corrections:** `PendingTmpRule` is now handled/stored and consumed by `manage_client` (`wt/auditgaps`); `PersistConfig Unset` works via `PERSIST_UNSET` (`:305,338,431`), runtime `Config Unset` still errors (`:1636`); `Monitor Set` records a patch that the runtime tick applies through every backend (`wt/monitors`: X11 RandR + Wayland/DRM output policy); `Input` Tap/NaturalScroll/LeftHanded/PointerAccel/AccelProfile/ScrollFactor only mutate config (`ipc_server.blood:1674-1722`, no backend apply). **`wt/config` update:** `Config` covers colors/keyboard/input/monitors and returns ConfigEffect-driven effects; `Config Unset` keeps Rust's `config unset requires --persist` error; `PersistConfig` validates before writing, applies live state and inherits disk/includes on Unset; `Reload` now goes through include-aware `reload_config`, emits exec/keyboard/focus effects and signals status restart when `status_command` changes; `Input` routes through the validated runtime map. **`wt/inputapply`:** Input commands and `Config Set input.*` reach `Backend.apply_input_config` on the next runtime tick via `input_config_fingerprint` (nested Wayland scroll factor, DRM live libinput devices; X11 config-only like Rust). |
| `config/` (5,653) | `config/config.blood` 590, `config_toml.blood` 1,196, `config_decode.blood` 416, `config_runtime.blood` 248, `config_load.blood` | **PARTIAL** | **Audit 2:** include-aware loader is wired at startup (`config_load.blood:84-106`, `session.blood:62-103`) and now on IPC reload (`wm/desktop.blood`). **`wt/config` update:** runtime get/set/list covers `colors.*`, `keyboard.*`, `input.*`, `monitors.*` with validation, map atomicity and `ConfigEffect` results applied by actions/IPC/runtime; `PersistConfig Unset` inherits disk/includes and updates live state; M14 full print-config template; M15 generated 2232-name libxkbcommon table with `0x` numeric keysyms, canonical hints, alias rejection and native xkbcommon cross-check. **`wt/h6` update:** `[[buttons]]` mouse binding config (target/modifiers/button/action), compiled 58-row Rust table + compat, template `buttons = []`, runtime `buttons.<target>.<mods>.<button>` get/set/list, dotted persisted form. Residual: host cursor/font apply seams (input apply landed on `wt/inputapply`), live re-grab after runtime `Config Set` on a button key (next reload/MappingNotify), `window.decor_hints`, animation preview switches, custom `[colors]` in `Backend.set_colors`; per-monitor `tag_slots` is now consumed at bar render time (`wt/monitors`). |
| `actions/` (2,252) | `wm/actions.blood` 1,811 | **PARTIAL** (`wt/menuptr`, `wt/hints`) | Catalog 111/111 and every name has an arm. **Audit 2 snapshot:** menu actions spawned nonexistent helpers, `draw_window` re-emitted geometry, `toggle_bottom_bar` ignored its argument, `set_mode placement` was a no-op and invalid numeric args became 0. **`wt/menuptr` update:** menu actions emit `instantwm-menu-request <action>` markers intercepted by the runtime (key/bar/IPC/`apply_effects_rt`; context-free `apply_effects` drops them); `draw_window` emits `instantwm-draw-request` consumed into `slop_start`; `toggle_bottom_bar` honors Rust `ToggleAction` (`toggle`/`on`/`off`+aliases) without mutating `bar.show_bottom`; `set_mode`/`mode_toggle` validate mode names and reject `placement` (`begin_tree_placement` error) with clean overview/placement transitions; `parse_named_action_checked`/`execute_named_checked` enforce Rust typed/numeric/config/tag-range errors (IPC `RunAction` reports them, key/bar direct dispatch no-ops instead of zeroing). The 22 overview-transition policy divergences were repaired on `wt/overview`. Tests cover pure actions/menu selection plus native runtime pointer/tray/status/draw/IPC paths. **`wt/hints`:** catalog has 112 entries (adds `resize_selected_aspect` for Rust `ResizeSelectedAspect`) and `down_key`/`up_key` snap-cycle in Floating lenses. |
| `mouse/` (7,822) | `runtime/mouse_runtime.blood` 3,425 | **PARTIAL** | **H3 fixed on `wt/focus`:** `should_hover_focus`/`apply_hover_focus_state` (`wm/focus.blood:610-710`) enforce FFM trigger rules, `window.ffm_float` vs floating lenses, never-focus/visibility and modal redirect; `handle_motion` gates monitor selection by `ffm_allows(PointerMotion)` and skips overview/placement, and resize-offer focus routes through the focus transaction (`runtime/runtime.blood:1245-1325`). **Audit 2 supersedes the original row:** title-bar drag/reorder/click, hover offers + nine cursor shapes, tag drag, tiled reorder/tree resize with insertion preview, slop path drawing, floating hover move/resize drags and edge cursors are present. Still missing/partial: edge snap (`snap_window_to_monitor_edges`), move-drop destination policy (`resolve_move_drop`, `complete_move_drop`, `handle_bar_drop`), float-drag bar drop/monitor transfer/clamp, tiled-drop bar policy, Super+drag on floating clients (Wayland/DRM `begin_interactive` no-op; X11 server drag bypasses model), unreachable Super+Shift+LMB chord, hard-coded 7 `chord_action` entries ignoring config (`runtime.blood:1062-1077`), 7 grabs vs 58 Rust `btn!` entries, size-hint/aspect resize, sidebar/bottom-bar gestures, hot corners, warp policy, tablet buttons. `floating_edges_at` (`mouse_runtime.blood:2359`) is unused and uses `snap_threshold`; region selection draws locally and passes an extra positional arg (`:3075-3077`); title free drop never transfers monitors and `.Tile` ignores `monitor_id` (`:2057-2102`). **`wt/h6` (H6) update:** config-driven mouse table (`EffectiveConfig.buttons`, 58 Rust rows + Super+Shift+LMB toggle compat) with `[[buttons]]`/runtime keys, exact-modifier `chord_action`/`bar_press_for_config`, fixed Super+Shift+LMB and configured overrides before drag dispatch, Super+Shift+RMB aspect resize, model-driven Super+LMB/RMB with no `begin_interactive` fallback, and config-derived X11 grabs (deduped modified root chords + per-client binds; Wayland/DRM share dispatch). **`wt/qares`:** thresholded click-vs-drag promotion implemented (`TitleDrag` armed on Super+client press, `DRAG_THRESHOLD` promotion to tiled move/tree resize or `FloatDrag`, Super+click preserved); X11 `_NET_WM_MOVERESIZE` CSD move/resize requests decode into the same runtime drags. Residual H4/H5 destination policy details are tracked in their own rows; M8 bottom-bar gesture state machine landed on `wt/input2`. **`wt/hints`:** M2 size-hint/aspect constraints in hover float/title drags and tree-resize compatibility are implemented (`constrain_resize_rect`, `constrain_aspect_size`); existing raw-delta behavior is preserved for unconstrained clients and tiled tree resize stays weight-based. **`wt/input2` (M8):** pure warp policy (`wm/warp.blood`: `clamp_into` with 10 px inset, monitor/client/snap targets, resize-corner helper) wired into monitor switch/select (keyboard + IPC), `warp_focus`, `follow_mon`, keyboard float move/resize, snap target centre and title-drag clamping; `CoreState.pointer_pos` caches the pointer sample. Sidebar target/volume swipe (`wm/gestures.blood`: 50 px right strip, bar+60 guard, bottom-band exclusion, whole-threshold `ins assist volume +/-` steps, vertical-adjust hover offer restored on release), bottom-bar target/region plus swipe/click-hold state machine (direction latches once at width/30 threshold; release runs exactly one of scroll left/right, toggle overview, click `ins launch`, hold `ins settings --gui` at >=400 ms; pointer capture/cursor projection), and hardcoded top-right hot corners (20x4 activate / 40x30 keep, latch once per entry, rearm on leave/capture, toggles default edge scratchpad on corner monitor without warp). **Hot-corner anti-thrash UX decision (user-confirmed):** Blood deliberately improves on janky Rust behavior — hysteresis via the nested keep zone means slow motion/jitter around the boundaries never re-triggers; the initial `HotCornerState.Unseen` latches silently if the pointer starts inside the corner at startup, so it only fires after leaving and deliberately re-entering activation. Tests cover slow motion/boundary jitter (`hot corner slow motion and boundary jitter cannot thrash`) and startup-inside latching (`hot corner startup inside corner latches silently until leave and reentry` + native runtime `hot corner at startup inside corner waits for leave and reentry`). Residual/UX: Super+right client drag keeps live-anchor geometry instead of Rust's corner warp (native X11 test stability); hot corner returns early on trigger; sidebar release offer suppressed over clients; no gesture sub-action config; details + UX questions in the wave note above. |
| `layouts/` (10,890) | `layout/layout.blood` 740, `layout_manager.blood` 351, `arrange.blood` 431, `insertion_targets.blood` 1,546 | **PARTIAL** | Tree core, presets, constrain/span solver, insertion scoring, reconcile, resize/swap/promote, per-tag memory, gaps, the full insertion-target planner (`insertion_targets.blood:1133-1546`) and placement actions (`placement_select/apply/cancel/swap_or_resize/cycle/center`, `wm/actions.blood:455-1000`) are present. Missing: `resize_commands`/`resize_ops` parity, `constraints.rs` as a module (logic is embedded in `insertion_targets`), and some tree-preset activation commands. |
| `monitor.rs` (1,240) + `backend/output{,/allocation,/intent,/lid}.rs` (1,306) | `backend/common/monitor_policy.blood` + model/actions | **PARTIAL** (`wt/monitors`, `wt/wlrender`) | **Audit 2:** X11 `apply_monitor_config` calls `plan_outputs` and writes RandR CRTCs; **`wt/monitors` update:** every backend now implements `apply_monitor_config` (X11 RandR mirror/refresh/VRR/lid, nested Wayland host output config, DRM enable/disable/lid with hardware modeset TODO(hw)); `reconcile_monitors` seeds hotplug monitors with configured UI metrics/scale/bar policy, resyncs existing metrics, emits `.KillWin` for removed monitor bars and `.Configure` for moved/sized bars, and keeps the model on empty outputs; `session.blood` applies monitor config at startup; per-monitor `tag_slots` resolves at bar render time; lid policy pure port + X11/DRM hooks. **`wt/wlrender` update:** `output_logical_size`/`output_transformed_size` port Rust logical geometry (transform swaps + scale ceil); `wayland_backend_outputs` reports logical monitor rects while `wmwl_outputs` keeps raw mode size for wl_output; nested/headless GLES2 renderer maps logical scene coords through output scale + wl_output_transform (0..7 including flips) into the raw mode-sized framebuffer; host pointer/touch raw coords round-trip through the same projection; `wmwl_screen` reports logical size. Residual: X11 CRTC scale unmodelled (Rust parity), DRM per-output modeset/position/transform/scale TODO(hw), nested Wayland fractional output scale is end-to-end (milli ABI/config, wl_output ceil, wp_fractional_scale 120ths, fractional logical sizing/mapping); DRM/multi-head fractional policy remains residual. |
| `output_mirror.rs` (1,016) | `backend/common/monitor_policy.blood` | **PARTIAL** (`wt/monitors`, `wt/wlrender`) | Mirror parsing and fit ladder are ported; **`wt/monitors`:** `monitor_apply_requests` resolves `mirror_of` explicitly into true clone/crop/disable CRTC requests with rotation-aware fit; Wayland nested and DRM apply paths consume `plan_outputs` (DRM hardware modeset TODO(hw)). **`wt/wlrender`:** `MirrorProjection` + `mirror_projection_fit`/`_fit_rotated`/`_unproject` port Rust `render/mirror.rs` exactly (contain letterbox/cover crop, centered integer offsets, degenerate None, transformed-orientation sizes); nested renderer has a real mirror projection path (`wmwl_set_output_mirror`, wired from Wayland `apply_monitor_config` for future multi-head) with contain bars/crop and source-content clipping tested in native pixels; single nested host has only one head so a distinct mirror source cannot be configured there (same limitation as Rust winit); DRM hardware mirror TODO(hw). |
| `systray/` (5,304) | `backend/x11/systray.blood`, `services/sni.blood`, `services/dbus_runtime.blood`, `systray/icon_theme.blood`, `x11_tray.c` | **FIXED (H15, `wt/systray`)** | **`wt/systray` update:** embedded `org.kde.StatusNotifierWatcher` + `org.freedesktop.StatusNotifierWatcher` alias/interface (`services/dbus_runtime.blood`: external-watcher probe via `NameHasOwner`, `RequestName` with `DO_NOT_QUEUE`, `/StatusNotifierWatcher` object, properties `RegisteredStatusNotifierItems`/`IsStatusNotifierHostRegistered`/`ProtocolVersion` via `Properties.Get`/`GetAll`, `RegisterStatusNotifierItem`/`RegisterStatusNotifierHost`, registered/unregistered/host signals, external coexistence and fallback takeover); item refresh watches `NewIcon`, `NewAttentionIcon`, `NewIconThemePath`, `NewStatus`, `NewTitle`, `NewToolTip`, `NewMenu` and DBusMenu `LayoutUpdated` with sender/`GetNameOwner` matching (then open statusbar tray menus queue one coalesced `GetLayout` refresh and only update/dirty on changed rows); theme-first icon preference with pixmap fallback (`services/sni.blood`, cached `IconTheme`); XEmbed host honors `systray.show`/`spacing`, follows the selected/pinned tray monitor bar and reports reserved width (`x11_tray.c`, `TrayHost` service); bar reserves SNI+XEmbed width with SNI slots shifted left and gates hidden systray; `systray.menu_backend`/instantmenu was already wired (`runtime/menu_process.blood`, `runtime/runtime.blood`). Residual UX check: extended refresh signals and both watcher interfaces go beyond current Rust watcher.rs, which only watches NewIcon/NewIconThemePath and serves org.kde; `systray.spacing` is wired to XEmbed host layout, while SNI layout keeps its fixed minimum visual padding. Tests: private-bus embedded watcher registration/discovery/signals/refresh/name-loss, external coexistence, theme-first/pixmap-fallback, X11 show-gate/width/manager monitor, bar width reservation/pinning/show gate, runtime gateway. |
| `client/` (5,002) | `wm/manage.blood` 320, `wm/rules.blood` 277, `wm/floating.blood` 758 | **PARTIAL** | **Audit 2 / `wt/focus` update:** manage/unmanage resolve replacement focus and track `last_client` (`wm/manage.blood:226-285`); hide/show helpers (`hide_client_with_focus`/`show_window_state`, `wm/manage.blood:305-345`) replace focus on hide and map on `unhide_all`; `refresh_properties` now applies modal/transient changes and reconciles modal focus (`runtime/runtime.blood:1385-1425`). **`wt/auditgaps` update:** PropertyNotify/`refresh_properties_outcome` updates title/class/instance/size hints/never-focus/urgency (`SetUrgency`), modal/transient/dialog state, re-runs config rules (no scratchpad promotion/pending-rule consumption), preserves tags/floating when unmatched, reports layout/bar invalidation and re-projects transient stacking; `manage_client` consumes pending tmp rules before config rules and pending launch contexts by startup id/pid. Still missing: no close preview/scale_client. **Update (`wt/ewmh`):** EWMH/ICCCM protocol details (`WM_STATE`, `_NET_CLIENT_INFO`/`_NET_WM_DESKTOP` restore, `WM_TAKE_FOCUS`, visibility transactions) are implemented. **`wt/secicon`:** `WindowProps`/`Client` carry security-context `SandboxMeta` and `xdg-toplevel-icon` pixels; rules match sandbox fields explicitly via `Rule.matches_meta`; property notify refreshes/clears both. **`wt/hints`:** `WindowProps`/`Client` also carry `min_aspect`/`max_aspect` adopted at manage time from X11 `WM_NORMAL_HINTS`; property refresh copies size hints and aspect fields live. **`wt/advx2`:** `WindowProps.position_explicit` (X11 USPosition/PPosition parse; Wayland false) drives Rust `sane_floating_spawn_rect` port at manage: automatic centering over parent/work area, explicit usable/partial/offscreen/oversized clamp/center/anchor, Recording into saved_float; rule FloatCenter/scratchpad clear explicit and FloatFullscreen/valid geometry preserve. |
| `bar.rs` (485) + `bar/` (5,607) | `ui/bar.blood` 1,784, `ui/bar_runtime.blood` 809, `ui/status_source.blood` 391, `ui/paint.blood` 104 | **PARTIAL** (`wt/monitors`, `wt/secicon`) | Tag cells, titles/status/tray hit slots, i3bar parsing, click events, status source/clock fallback, hover, paint list exist. **Audit 2 snapshot:** status-block click did not reset overview/named mode first. **`wt/menuptr`:** `status_text_mode_reset`/`apply_bar_position` exits overview/placement/named mode and consumes the status press before producer clicks or the status button map (Rust `bar.rs:313-330`); runtime + pure regression tests; default-mode clicks and tag/title cells unchanged. **`wt/monitors`:** per-monitor `tag_slots` resolved at render time (named > wildcard > `bar.tag_slots`), bar windows reconfigure on monitor rect/metric changes and removed monitor bars are destroyed via `.KillWin`; no `BarChange` invalidation/coalescing (single `dirty_bar`); XEmbed tray width now reserved on the selected/pinned tray monitor (`wt/systray`); **`wt/secicon`:** title cells render xdg-toplevel-icon pixels via `PaintList.Blit` scaled to bar height (text fallback when absent/invalid/cleared; property notify dirties bar), while arbitrary bar image widgets remain absent. **`wt/qares`:** the bottom gesture strip paints only its status background + centered blended grab-handle pill (16 px height kept), not clipped bar text. |
| `menu.rs` (696) + `menu_presenter.rs` (285) | `ui/menu_ui.blood` 212, `wm/menus.blood` 1,350, `runtime/menu_runtime.blood`, `runtime/menu_process.blood` | **PORTED (`wt/menuptr`)** | **`wt/menuptr` update:** WM choosers (window switcher, layout chooser, property editor) are external instantMENU sessions built with Rust argv/markup/snapshots (`wm/menus.blood`), pointer selection/activation/dismissal belongs to instantMENU; action dispatch emits `instantwm-menu-request` markers consumed by `intercept_menu_spawns` on key/bar/IPC/`apply_effects_rt` (no missing helper spawns). Native bar-rendered tray menu has `Menu.select_index` hover selection without focus theft and press/release activation/cancel via bar hit testing. The prior in-process chooser painter was removed in b362b35; the audit snapshot below is superseded. |
| `window_menu.rs` (287) | `wm/menus.blood` + `runtime/menu_runtime.blood` + `runtime/menu_process.blood` | **PORTED (`wt/menuptr`)** | Switcher candidates/options/choices and answer validation match Rust; external instantMENU owns pointer selection; key/bar/IPC `window_menu`/`window_menu_reverse` actions emit presenter requests consumed by the runtime instead of spawning nonexistent helpers. Tests: pure menu tests + native instantMENU argv/stdin/answer/pointer routing (`runtime/menu_process_tests.blood`, `ui/bar_runtime_tests.blood`). |
| `window_properties.rs` (642) | `wm/menus.blood` + `runtime/menu_runtime.blood` + `runtime/menu_process.blood` | **PORTED (`wt/menuptr`)** | Rust one-shot property action list (lock/sticky/placement/fake-policy/exit-fullscreen/restore-scratchpad) with title heading, bar anchoring and snapshot replay matches; pointer row selection/editing is delegated to instantMENU like Rust (no persistent inline editor invented); title right-click and `window_properties` action (including IPC) reach the presenter via the runtime intercept. UX question: a persistent field-editing workflow would be new UX beyond Rust. |
| `floating/` (2,144) | `wm/floating.blood` 758 | **PARTIAL** (`wt/hints`) | Placement toggles, center, fullscreen/fake-fullscreen, maximize requests, scratchpad promote/show/hide/toggle/restore and edge geometry exist. **Audit 2:** `snap_advance` (`floating.blood:174-210`) had no caller; Rust `change_snap`/`reset_snap` semantics missing (`floating/snap.rs:33,117`): `float_resize_step` cleared `snap` without restoring saved geometry (`floating.blood:152-170`) and `title_start_move` cleared it without restoring geometry/border/raise (`mouse_runtime.blood:1845-1857`); no size-hint/aspect constraints in interactive resize; `set_window_mode`/`WindowModeRequest` absent. **`wt/hints` update (M2/M3):** `snap_advance`/`change_snap` now save free geometry, save/restore border across Maximized, restore saved rect on None, raise, hint-constrain/configure, warp pointer and focus; `reset_snap` restores saved free geometry/border and raises, called before snapped resize/move (`float_resize_step`, `float_move_step`, hover FloatDrag, `title_start_move`, `resize_selected_aspect`); `down_key`/`up_key` wire snap cycling in Floating lenses. `resize_selected_aspect` named action and size-hint/aspect-constrained interactive float/keyboard resize added. Residual: `set_window_mode`/`WindowModeRequest` absent; Rust `key_move` does not reset snap (Blood does); `constrain_size` Rust min-aspect inversion corrected via `constrain_aspect_size`. |
| `overview.rs` (823) | `wm/overview.blood` 398 | **PARTIAL** | Card order, weighted grid, neighbor navigation, hover-at, toggle and eligibility exist. **`wt/focus` update:** overview exit now resolves focus for restored/selected views through `focus_resolve` (`core_state.blood:155-187`, `overview.blood:295-385`) and overview navigation tracks focus via the transaction. **Audit 2:** state only had `saved_tags`/`saved_selected`, exit skipped moved geometry/selected tags, `overview_confirm` had no caller, hover mutated real `mon.selected` and `overview_focus_direction` emitted `FocusWin`, and card gestures/`follow_focus` were absent. **Fixed on `wt/overview` (H9):** `OverviewState` stores `window_order`/per-window `restore_geometry`/`active_window`/`last_pointer_position`; entry snapshots geometry/order; `overview_arrange` reconciles order and snapshots windows mapped during overview; confirm/cancel restore geometry/tags/focus/z-order; `overview_confirm` is the unified production exit; hover and keyboard navigation are overview-local (`follow_focus` reconciles real focus); Rust action transition policy wired; card gestures tap/upward-close/cancel wired through runtime press/motion/release with suspended title/tag gestures. **`wt/qares`:** card origins clamp to keep unclipped unscaled cards inside the work area (overlapping hand preserved; oversized cards anchor top-left). UX questions: no grid-slot reorder in Rust card drag; plain Esc/Return/arrows/Tab override desktop bindings in overview. |
| `tags/` (1,992) | `wm/tags.blood` 218 | **PARTIAL** | View ops, client tagging, shift, sticky, distribute, naming and bar tag-cell policy are present. **Audit 2 fixed on `wt/focus` (H1):** `finalize_view_change` and the `*_state` view/tag wrappers (`wm/tags.blood:253-356`) resolve focus through `focus_resolve` and return effects; tag actions (`ViewTag`/`ToggleViewTag`/`SwapTags`), bar tag release (`apply_tag_release_state`, `runtime/mouse_runtime.blood:1866`), title-bar tag drops, IPC `TagWindow`/`NetCurrentDesktop`/`NetWmDesktop` and overview exit use them. **Update (`wt/ewmh`):** EWMH desktop root/client properties are now published and synced from `ewmh_snapshot` (`wm/tags.blood`) through `Backend.sync_ewmh` (`runtime/runtime.blood`, `backend/x11/x11_backend.blood`); `_NET_WM_DESKTOP` moves preserve the requested tag via `reassign_client_monitor`. **`wt/auditgaps` update:** `send_to_monitor` now ports Rust's `FloatingProportional` (relative work-area position, saved floating geometry, raise) vs `DirectTransfer` strategy with `plan_send_to_monitor`/`SendToMonitorStrategy`/`Model.id_in_direction` selection, preserve/follow focus/MRU/`last_client` behavior, and tests for direction wrap/planner/strategy/follow. |
| `focus.rs` (1,641) | `wm/focus.blood` 365 + runtime | **PARTIAL** | `focus_resolve` (MRU/first-visible/modal) and `focus_commit` exist, plus stack/directional/wrap/activate. **Audit 2 fixed on `wt/focus` (H2/H3):** transaction helpers `focus_commit_with_previous`, `focus_resolve_commit*`, `select_monitor_focus`, `update_modality`, `reconcile_modal_focus` (`wm/focus.blood:173-275`) route view changes, manage/unmanage, monitor switch/transfer, hide/show, scratchpad show/hide/restore, IPC focus and modal client-message/property updates through resolution instead of clearing focus; `CoreState.last_client` is assigned on focus moves and `focus_last_client` shows scratchpads and swaps back (`wm/actions.blood:312-355`); `should_hover_focus`/`apply_hover_focus_state` (`wm/focus.blood:610-710`) implement trigger/scene-change, `ffm_float`, never-focus/visibility and modal redirect rules, and `handle_motion`/`handle_hover` gate monitor selection by FFM trigger while skipping overview/placement (`runtime/runtime.blood:1245-1380`). Residual: H7/H8 focus-facing protocol gaps are fixed on `wt/ewmh` (`WM_STATE`, `WM_TAKE_FOCUS`, EWMH sync); H9 overview active-card state/gesture split is fixed on `wt/overview` (`overview_apply_follow_focus` in `focus_commit`, no real focus during overview hover/navigation). |
| `core_state.rs` (1,159) + `core_state/` (2,489) | `core/core_state.blood` 243 | **PARTIAL** | Mode enum, placement session, pending hides, status override, overview view save, keyboard-layout index, pending tmp rules, `pending_launches` and `hook_env` exist (`wt/auditgaps` adds the launch queue/hook env). **Audit 2 update on `wt/focus`:** `last_client` is now tracked by the focus transaction (Rust commit_focus_transition) and used by `focus_last_client`/scratchpad show; `exit_overview` runs a focus handoff on restored/selected views (`core_state.blood:155-187`). **`wt/overview` (H9):** overview now saves `window_order`/`restore_geometry`/`active_window`/`last_pointer_position` and card-gesture state (`overview_drag`), restoring geometry/tags/focus on exit; keyboard navigation arrows/Tab/Return/Escape and card gestures drive overview-local state. Still missing: generic interaction/hover/drag-capture state, keyboard MRU, interaction outline, derived layout targets or binding config. **`wt/input2` (M8):** CoreState now carries `pointer_pos` (warp policy sample), `sidebar_drag`, `bottom_bar_drag` (Rust gesture state machines) and `hot_corner` (`HotCornerState` Unseen/Ready/Latched with 20x4/40x30 zones and startup-silent latch); active gestures join `pointer_gesture_active` and Escape/overview cancellation clears/ungrabs them. |
| `keyboard.rs` (559) | `core/keyboard.blood` 160 | **PARTIAL** (`wt/hints`) | Binding scopes, placement chord rules, numlock cleaning and passive bindings are present. Missing: Alt-Tab MRU `alt_tab_key` (`keyboard.rs:168`), plus some keysym-handling details. **`wt/hints`:** `down_key`/`up_key` now match Rust `alt_tab_key` in Floating lenses (snap cycling) while keeping focus-stack cycling in tiling layouts. |
| `keyboard_layout.rs` (196) | `core/keyboard_layout.blood` 279 | **PORTED** (`wt/keymap`) | Layout list model, active selection, cycle/by-name/add/remove and option/model/swap-escape folding match Rust. **H13 fixed on `wt/keymap`:** `layout_plan`/`layout_plan_at`/`layout_keymap_plan` produce backend-neutral plans; actions, IPC keyboard/reload and config runtime keyboard changes emit `.SetKeyboardLayout` (`core/model.blood`) routed by `runtime.apply_effects` to `Backend.set_keyboard_layout`. X11 spawns `setxkbmap` with `layout_plan_argv`; nested Wayland/DRM call `wmwl_set_keyboard_layout` (`wayland_input.c`), rebuild the host keymap with `xkb_keymap_new_from_names`, re-send `wl_keyboard.keymap`, update WM keysym/binding translation and ignore parent keymap overwrite. `run_session` applies the configured layout at startup (x11/nested/drm). Residual: DRM/libinput hardware TODO(hw); X11 argv keeps Blood split `-option` shape. |
| `reload.rs` (200) | `wm/desktop.blood` + `runtime.blood` + `ipc/ipc_server.blood` | **PARTIAL** (`wt/config`, `wt/monitors`) | **`wt/config` update:** include-aware `reload_config` (records `config_errors`, keeps active config on failure), status-source restart via `IpcServer.pending_status_restart` + runtime `restart_status_source` when `status_command` changes, keyboard-layout re-apply spawn, focus refresh, monitor UI metric resync and backend theme palette push on reload; runtime still reapplies monitor config by fingerprint. **`wt/monitors`:** reload marks layout/bar dirty so bar geometry reconfigure and monitor policy apply follow; reload/hotplug resync configured monitor metrics. Residual: root EWMH desktop props (H7), host font reload, cursor backend apply queue (input apply landed via fingerprint on `wt/inputapply`; keymap H13 landed). |
| `hooks.rs` (326) | `wm/desktop.blood` + `runtime/runtime.blood` | **PORTED** (`wt/auditgaps`, `wt/hostwire`) | Snapshot/diff/dispatch (`hook_dispatch`) computes `INSTANTWM_HOOK_EVENT`/`INSTANTWM_MONITORS`/`INSTANTWM_MONITOR`; `tick_monitor_hooks` stages each `HookRun` env on `CoreState.hook_env` around action execution and `apply_effects_rt` passes it plus `DESKTOP_STARTUP_ID`, `INSTANTWM_SOCKET`, inherited display env, `INSTANTWM`/`INSTANTWM_BACKEND` and (Wayland/DRM) `XDG_ACTIVATION_TOKEN` from `Backend.spawn_env` to spawned children, recording pending launches. Residual: Wayland activation-token launch context is limited to startup id on surfaces that present the token before adoption props are read. |
| `runtime.rs` (556) | `runtime/runtime.blood` | **PARTIAL** | Runtime owns the poll loop, motion coalescing, monitor fingerprint apply, monitor lifecycle reconciliation and animation queue. **`wt/anim2`:** animation queue now carries border-width interpolation/anchors and per-frame `SetBorder`+`Configure` via `runtime/animation.blood` (no host geometry changes outside the effect vocabulary). **`wt/monitors`:** hotplug metrics resync, removed-bar destruction and surviving-bar reconfiguration; monitor apply invoked on startup/fingerprint/events for all backends. **`wt/auditgaps`:** hook env + spawn env/launch metadata wired through `apply_effects_rt`/spawn helpers; status-source restart landed on `wt/config`. Still missing separate work queues, cursor apply queue, layout-work targets and several pending-work orderings of `runtime.rs` (input apply fingerprint tick landed on `wt/inputapply`). |
| `startup/` (294) | `core/startup.blood` 131 + `wm/desktop.blood` + `session.blood` | **PARTIAL** | CLI flags, backend detection, config path, autostart, exec/exec_once exist. `--print-config` (`core/startup.blood:68-91`) is generated from the 43-key registry and omits colours, keyboard, input, monitors, keybinds, desktop keybinds, rules, hooks, modes and tablet buttons; Rust serializes full default `UserConfig` (`startup/mod.rs:83-88`). **Update (`wt/ewmh`):** X11 session environment export is implemented (`session.blood` `session_env_plan`/`export_x11_session_env`; `x11_core.c` `wm_env_set`/`wm_env_unset`/`wm_session_env_notify`): skips live nested Wayland sessions, sets `XDG_SESSION_TYPE=x11`/desktop variables, clears `WAYLAND_DISPLAY`/`WAYLAND_SOCKET`, and updates systemd/D-Bus activation env. **`wt/auditgaps` update:** startup aliases/autostart/exec_once/exec route through `spawn_argv_runtime`/`spawn_shell_runtime`, receiving `INSTANTWM_SOCKET`, `DESKTOP_STARTUP_ID`, inherited display env and pending-launch tracking, with `CoreState.hook_env` support for hook actions. **`wt/hostwire` update:** spawn env carries `INSTANTWM=1`/`INSTANTWM_BACKEND=x11|wayland-nested|wayland-drm`; nested Wayland/DRM sessions pre-mint startup `XDG_ACTIVATION_TOKEN`s consumed by startup spawns; action/IPC/portal/hook spawns mint fresh tokens via `Backend.spawn_env`; `--print-config` full default template remains from `wt/config`. Residual: token pool is not bound to each startup id, and Blood does not mutate its own process env for `INSTANTWM`/`INSTANTWM_BACKEND`. **`wt/config`:** `--print-config` emits the full default UserConfig-shaped TOML (decoder round-trip golden tests). |
| `contexts.rs` (997) + `backend/mod.rs` (202) | `runtime/backend.blood` 255 | **PARTIAL** | The `Backend` service now also carries `apply_monitor_config`, `create_overlay`, `grab_drag_pointer`/`ungrab_drag_pointer`, `sync_modal_atom`, `sync_ewmh` and `apply_visibility` (`runtime/backend.blood:58-125`) vs `WmCtx`'s much larger surface. Still not in the seam: bar reconciliation/destruction, cursor-theme/size apply, window animations, modal keyboard, per-tag property sync (keyboard layout and `wt/inputapply`'s `apply_input_config` have landed). Wallpaper helper lifecycle is runtime-owned in `services/wallpaper.blood` (not a Backend seam method). **`wt/anim2`:** geometry + border-width animations are driven backend-neutrally from `runtime/animation.blood` through per-frame `SetBorder`/`Configure`/`apply_visibility` and the overlay preview path; no opacity/scale frame exists in Rust, while committed-size/offscreen-resize host timing remains outside the seam. |
| `types/` (7,444) | `core/types.blood` 545 (+ types spread over `model.blood`, `config.blood`, `ipc.blood`) | **PARTIAL** (`wt/hints`) | **Audit 2:** `Client.min_aspect`/`max_aspect` fields exist (`core/model.blood:238-239,264-265`) but were never parsed or read; **`wt/config` update:** `keysym_table` is now a generated 2232-name table matching libxkbcommon case-insensitively (native cross-check), with `0x` numeric spelling, alias rejection and config-decode hints. **`wt/hints`:** `SizeHints.constrain_with_aspect` + pure `constrain_aspect_size` added; X11 `size_aspect_at` parses `PAspect` into `WindowProps`/`Client` fields and `manage_client` adopts them (Wayland `WmwlProps` host wire still has no aspect fields; `runtime/client_messages.blood` refresh copies aspect fields). Still missing: `Modifier` enum/`ModifierNameError`, full keysym constants, monitor z-order/tag-state helpers, client iterators, button/command types. |
| `geometry.rs` (461) | `core/types.blood` + `layout/arrange.blood` + `mouse_runtime.blood` | **PARTIAL** (`wt/hints`) | Basic rect algebra and gaps present; `client_total_rect`, `contains_resize_border_point`, `is_at_top_middle_edge` live in `mouse_runtime.blood`. **`wt/hints`:** `constrain_size`/aspect constraints (`constrain_with_aspect`, `constrain_aspect_size`) and interactive edge anchoring in `constrain_resize_rect` are implemented (hover float/title/keyboard resize). Missing exact policies: `enforce_minimum`, `with_size_hints`, `clamp_position`, `intersects_other`. **`wt/input2` (M8):** replaced mislabeled `title_clamp_into` with `clamp_into` in `wm/warp.blood`, matching Rust `warp::clamp_into` (10 px padding, `>` edge comparisons) plus `warp_corner_for_edges`; title drags, warp_focus, monitor switches and snap warps use the shared helpers. |
| `animation.rs` (356) | `runtime/animation.blood` 1270 | **PORTED** (`wt/anim` + `wt/anim2`) | **`wt/anim` update:** `runtime/animation.blood` (split out of `runtime.blood` in W6) ports ease-out cubic/rounding, spawn start/slide, tag-slide incoming windows, layout-preview `set_target`/`tick` retargeting (`LayoutPreviewAnimation`), Rust durations (167 ms default; 117 ms float moves; 233 ms emphasized scratchpad/fullscreen; 333 ms decorative show; 129 ms preview), speed/disable/threshold policy, and action/bar/IPC/keyboard-placement/tiled-drag call sites. **`wt/anim2` update:** adds border-width interpolation, framed rect + near/far surface anchors, placed/displayed border tracking, per-frame `SetBorder`+`Configure` and border-aware starts/visibility; no opacity/scale frame exists in Rust. |
| `util.rs` (199) | `runtime/runtime.blood:232-279` | **PARTIAL** | Detached spawns and stderr reporting exist. Missing: `DESKTOP_STARTUP_ID`, hook env and display/launch environment on spawn, pending-launch tracking, process-group signalling helper; `std.sys.IoChild.abort` is used for status close (`ui/status_source.blood:143-147`). |
| `fuzzing/` (343) + `fuzz/fuzz_targets/wayland_actions.rs` + `bin/instantwm-fuzz.rs` | `fuzz/*_tests.blood` 1,110 | **PARTIAL** | Blood now has 4 fuzz/stress suites (16 tests): config/keysym decoding, IPC JSON codec, layout invariants, TOML and backend wire-event decoders (`instantwm/fuzz/`). The Rust side is a replayable hostile-Wayland-client harness (`src/fuzzing/mod.rs`, 512-action limit, 3 clients) plus the `instantwm-fuzz` replay binary; that harness and the seed corpus are not ported. |
| `model.rs` (903) | `core/model.blood` 904 | **PORTED** | All model behaviour is present; the API is index/lookup-based instead of Rust's reference-based accessors. |
| `ipc_types.rs` (727) | `ipc/ipc.blood:140-640` | **PORTED** | All 25 `IpcCommand` variants, every sub-command variant and all 21 `Response` variants exist (verified by enum diff); type simplifications and the JSON wire format are documented (`ipc.blood:8-45`). |
| `constants/` (26) | `runtime/animation.blood` | **PORTED** (`wt/anim`) | **`wt/anim` update:** all Rust animation constants are present (`DEFAULT_ANIMATION_MS`, spawn/tag slide distances, 117/233/333 ms role durations, 129 ms preview duration, distance threshold, frame interval). |
| `wm.rs` (65) | `core/model.blood` + `core/core_state.blood` | **PORTED** | The `Wm<B>` wrapper role is filled by `CoreState` + the `Backend` effect service; backend kind is a string. |
| `lib.rs` (57) + `main.rs` | `main.blood` 231 | **PORTED** | Module wiring is replaced by the package layout; the entry point parses the CLI, prints help/version/actions/config, auto-detects the backend and runs the shared session. |
| `test_support.rs` (228) | `runtime/backend.blood` FakeBackend + per-test helpers | **PORTED** | Equivalent test scaffolding: a `FakeBackend` implementing the effect service, plus host selftests for X11/Wayland. |

---

## Cross-cutting surfaces

### Named actions (`actions/named.rs` vs `action_catalog()` + dispatcher)

- Catalog: **111 Blood / 111 Rust**, identical name sets (diff of `named.rs` `name:` literals against `ad("...")` entries). `view_tag` is now present (`wm/actions.blood:1096`, dispatcher `:782`).
- Dispatcher: every catalog name has a match arm. But an arm is not parity:
  - `draw_window` now emits an internal draw request intercepted by `intercept_menu_spawns` into `slop_start` (same gesture as key/bar; IPC/hooks included) instead of re-emitting geometry (`wt/menuptr`).
  - `window_menu`, `window_menu_reverse`, `window_properties` and `layout_menu` now emit `instantwm-menu-request <action>` presenter requests consumed by the runtime on key/bar/IPC/`apply_effects_rt` paths (`wt/menuptr`); no nonexistent helper binary is spawned, and context-free `apply_effects` drops the marker.
  - `toggle_bottom_bar` honors `[toggle|on|off]` (+`true`/`1`/`false`/`0`) across monitors without mutating configured `bar.show_bottom` (`wt/menuptr`).
  - `set_mode`/`mode_toggle` validate mode names like Rust: configured named modes and overview/default switch with overview/placement cleanup; `placement` is rejected with Rust's `begin_tree_placement` error (`wt/menuptr`; flagged UX: placement sessions only enter via `begin_tree_placement`).
  - `parse_named_action_checked`/`execute_named_checked` enforce Rust typed/numeric argument and runtime validation (including `inc_gaps`/`inc_master_count`/`dec_gaps`/`set_border`/`view_tag`/config actions) and IPC `RunAction` returns Rust-style errors; direct key/bar dispatch treats errors as a no-op instead of using zero (`wt/menuptr`).
- Overview transitions: carried from the original audit (not re-measured at `d582511`): Rust has explicit entries (default Confirm); Blood encodes 9 Cancel and 49 Preserve groups (`wm/actions.blood:17-38`), giving **22 divergences**: `draw_window`, `window_menu`, `window_menu_reverse`, `window_properties` (Rust Confirm, Blood Preserve); `focus_last` (Rust Cancel, Blood Preserve); `focus_stack` (Rust Preserve, Blood Cancel); `prev_keyboard_layout` (Rust Preserve, Blood Confirm); and all 13 `placement_*` navigation/swap/resize actions plus `placement_center` (Rust Confirm, Blood Preserve).

### IPC commands (`ipc_types.rs` vs `ipc.blood` / `ipc_server.blood`)

Type layer: complete (25 commands, 21 responses). Server behaviour at `d582511` (audit 2 refreshed):

| Command | Blood | Notes |
|---|---|---|
| Status, Reload, RunAction, UpdateStatus | handled | **`wt/config`:** `Reload` uses include-aware `reload_config`, re-emits `exec`, re-applies the keyboard layout, refreshes focus, and marks `pending_status_restart` when `status_command` changes; runtime resyncs metrics/palette and restarts the status source. Residual: EWMH desktop props (H7), host font/cursor applies (input apply landed on `wt/inputapply`). **`wt/menuptr`:** `RunAction` runs the same checked parse/execute and menu/draw intercept path as key/bar dispatch (runtime tick + `apply_effects_rt`), reporting typed/mode/config/tag-range errors |
| Tag (List/Name/Reset), LayoutList, LayoutStatus, ListModes, ListKeybinds | handled | `TagWindow` and desktop/tag view paths resolve focus through the transaction (`wt/focus` H1); EWMH root desktop property sync remains H7 |
| GetTheme, ListThemes, SetTheme | handled | `SetTheme` updates theme + colors; host fonts/colours not reloaded globally |
| Monitor | Switch/Next/Prev/Set handled; List/Modes via query | Switch/Next/Prev re-resolve focus on the destination monitor and track `last_client` (`wt/focus` H2); `Set` records a patch; runtime tick applies it on X11 via RandR (fingerprint, `runtime.blood:1647-1656`), Wayland/DRM `apply_monitor_config` is a no-op; `Modes` is read-only |
| Window | List/Info/Focus/Resize/Close handled | `Window Focus` unhides then uses `activate_client_state` (monitor select + resolved focus + history); `Window Resize` transfer preserves/resolves focus on the source monitor (`wt/focus` H2) |
| Scratchpad | Status/Show/Hide/Toggle/Resize/Create/Restore handled | |
| Keyboard | List/Status/Next/Prev/Set/Add/Remove/SwapEscape handled | Layout changes spawn `setxkbmap` on all backends (`core/keyboard_layout.blood:59-97`), so Wayland/DRM keymap does not change |
| Input | List/Devices/PointerAccel/AccelProfile/ScrollFactor/NaturalScroll/Tap/LeftHanded handled | **`wt/config`:** stored through the validated runtime map path and modelled as `ConfigEffect.Input`. **`wt/inputapply`:** live apply wired through `Backend.apply_input_config`: nested Wayland updates the host scroll factor, DRM reapplies tap/natural-scroll/accel/pointer-accel/left-handed to the live libinput device list; IPC Input, `Config Set input.*`, reload and startup apply once per change via fingerprint; X11 stays config-only like Rust. Residual: DRM hardware TODO(hw), `map_to_output` touch mapping not applied, `PersistInput` disk-only until reload |
| Config | Get/Set/Toggle/SetMany/List handled; Unset rejected without persist | **`wt/config`:** covers colors/keyboard/input/monitors with strict validation and ConfigEffects applied to state (bar policy/metrics, keyboard re-apply, monitor fingerprint); `Config Unset` matches Rust (`config unset requires --persist`), while `PersistConfig Unset` removes/validates/applies live and inherits disk/includes |
| PersistConfig/PersistMonitor/PersistKeyboard/PersistInput | handled (TOML patching) | **`wt/config`:** PersistConfig Set/SetMany/Toggle/Unset validate before write, patch file atomically, apply live config/effects and inherit disk/includes on Unset (all-default map entries removed); missing-key Unset succeeds. Persisted monitor/keyboard/input edits still apply on next reload/tick; EWMH root props H7 |
| Wallpaper | handled | **`wt/wallpaper`:** `route_wallpaper_command` uses `wallpaper_argv` (`feh --bg-fill <path>` detached on X11; `swaybg -i <path> -m fill` on Wayland/DRM/nested, fixing the old flag order) and runtime `intercept_wallpaper_spawns` feeds the `WallpaperProcess` lifecycle manager (coalesce latest, owned replace/reap, exit warnings, bounded shutdown); tests in `services/wallpaper_tests.blood` (pure + native fake swaybg, IPC integration) |
| Test | handled | gated on `INSTANTWM_TEST=1` (`:1553-1560`) |
| PendingTmpRule | handled | `ipc/ipc_command.blood` accepts Add/List/Cancel and stores `pending_tmp_rules`; `manage_client` now consumes the first matching rule before config rules and drops expired entries (`wt/auditgaps`, `wm/manage.blood`, `wm/rules.blood`) |

The wire format is still JSON rather than bincode (`ipc.blood:8-16` vs `ipc/mod.rs:260-274`); the Blood `ctl` client is the only client that works with the Blood WM.

### Configuration (`config_toml.rs` vs `config_toml.blood` / `config.blood`)

Sections parsed in both: `theme`, `[colors]`, `[fonts]`, `[window]`, `[bar]`, `[layout]`, `[tags]`, `[focus]`, `[animations]`, `[cursor]`, `[systray]`, `[keyboard]`, `[input.<id>]`, `[monitors.<name>]`, `[[rules]]`, `[[hooks]]`, `[[keybinds]]`, `[[desktop_keybinds]]`, `[modes.<name>]`, `exec`, `exec_once`, `status_command`, `disable_default_desktop_keybinds`, plus `[[tablet_buttons]]`. Blood additionally accepts `[[buttons]]` mouse bindings (`wt/h6`): Rust compiles its 58-entry table in `config/buttons.rs` only, so `[[buttons]]` is a Blood config extension matching `target`, `modifiers`, `button`, `action`.

Audit 2 update: `includes` is now wired into the startup loader (`config_load.blood:84-106`, used by `session.blood:62-103`), and the legacy top-level `raise_floating_on_click` plus unknown-key rejection match. **`wt/config` update:** IPC reload is include-aware and refreshes status/UI metrics/theme/focus; runtime get/set/list covers `colors.*`, `keyboard.*`, `input.*`, `monitors.*` with validation and ConfigEffect application, plus `Config Unset`/`PersistConfig Unset` live semantics; keysym names use a generated 2232-entry libxkbcommon table (dead keys/F13+/XF86/legacy scripts/`0x` hex, canonical unknown-key hints, non-XKB aliases rejected) cross-checked natively; `[colors]` accepts the Rust `normal` key (with legacy `no_hover` fallback). Remaining parsed-unused or backend-pending: `window.decor_hints` (backend decoration policy), `cursor.theme`/`cursor.size` (host cursor theme apply seam); per-monitor `monitors.<name>.tag_slots` is now consumed at bar render time (`wt/monitors`); `window.ffm_float`, `systray.menu_backend` and the animation preview switches (`wt/anim`: keyboard placement / tiled drag outline transitions) are wired.

### Default keybinds (`config/keybindings.rs` vs `config_decode.blood`)

- Global: Rust 123 literal `key!` entries + 54 generated tag chords = 177; Blood 129 `keys.push` statements (6 of them inside the 9× tag loop) = 123 + 54 = 177. A name-level diff of bound named actions finds no action bound on only one side; a full chord-by-chord keysym diff was not attempted.
- Desktop: 29 = 29. Placement: 29 = 29.
- The previous audit's mic-mute "divergence" was a false positive: Rust's `media::MIC_MUTE` is literally `["ins","assist","run","vm"]` (`config/commands_common.rs:19`), the same command Blood binds to `XF86AudioMicMute` (`config_decode.blood:276`).

### Default mouse buttons (`config/buttons.rs` vs `config_decode.blood`)

- Blood `default_buttons()` compiles all 58 Rust `get_buttons()` rows in order
  (Bar cells 45, BottomBar 1, Root 7, ClientWin 5) plus one explicit Blood
  compatibility row: `ClientWin Super+Shift+LMB -> toggle_floating` (the old
  hard-coded chord; Rust's table has no such row — UX question).
- Bar-cell actions map onto `BarPress` at dispatch (window/tag/close targets);
  ClientWin/Root/BottomBar resolve via `chord_action` from the effective
  config. `[[buttons]]` overrides defaults in place, appended rows are user
  bindings, `action = "none"` unbinds; runtime config exposes
  `buttons.<target>.<mods>.<button>`.
- Passive grabs: 13 default ClientWin/Root rows dedupe to 6 modified root
  chords (plain presses come from normal root/client selection so content
  clicks replay); 4 Caps/Num lock variants when NumLock exists (2 otherwise);
  per-client bind table cap 64, root grab cap 256. Wayland/DRM receive all
  pointer buttons and use the same runtime dispatch.

### Default rules

14 compiled rules on both sides with the same classes and float behaviours (Rust `config/rules.rs:22-50`; Blood `wm/rules.blood:136`). Rule matching fields all exist; `rule.monitor` is now applied on manage (`wm/manage.blood:131`). **`wt/secicon`:** `Rule.matches_meta` adds explicit `sandbox_engine`/`sandbox_app_id`/`sandbox_instance_id` matchers fed from `wp_security_context_v1` metadata (`WindowProps.sandbox`/`Client.sandbox`); unsandboxed windows and rules without sandbox matchers keep identical behaviour, and no implicit sandbox app_id→class fallback is applied (open UX/policy question; TOML rule parsing of the new keys still needs a config-file edit).

### Themes

7 themes on both sides: classic, catppuccin latte/frappe/macchiato/mocha, nord, gruvbox (Rust `config_toml.rs` ColorTheme; Blood `config.blood:9-11`). The `[colors]` override schema is fully parsed in Blood (`config_toml.blood:1155` `apply_colors`).

### System tray protocols

- StatusNotifierItem (D-Bus): **`wt/systray` (H15)** — embedded `org.kde.StatusNotifierWatcher`/`org.freedesktop.StatusNotifierWatcher` service with properties, registration methods and signals; external watcher coexistence; item icons prefer themed `IconName` then pixmap fallback with caching (`services/sni.blood`, `systray/icon_theme.blood`); all SNI refresh signals (`NewIcon`, `NewAttentionIcon`, `NewIconThemePath`, `NewStatus`, `NewTitle`, `NewToolTip`, `NewMenu`) and DBusMenu `LayoutUpdated` refresh tray state/bar; `systray.menu_backend`/instantmenu presentation was already wired and verified (`runtime/runtime.blood`, `runtime/menu_process_tests.blood`).
- XEmbed (X11): **`wt/systray` (H15)** — `systray.show`/`spacing` gate host tray start and map state (`session.blood`, `x11_tray.c`); the host follows the selected/pinned tray monitor's bar via `TrayHost.set_bar`; bar reserves SNI+XEmbed right-edge width (`ui/bar_runtime.blood`), and manager windows sit at that bar's right edge. Docking remains gated on `systray.show`.

### Man page and README

- Man page: Rust `instantwm.1` is 313 lines (OPTIONS, USAGE, CUSTOMIZATION, KEYBIND CONFIGURATION, SEE ALSO/ISSUES/BUGS). Blood `instantwm/instantwm.1` is 69 lines (OPTIONS, CONFIGURATION, KEYBINDINGS, IPC, ENVIRONMENT, FILES): no keyboard/mouse command reference, no modifier/keys tables.
- README features: the Blood README is a port description whose layout block is stale (`actions.blood # 110 named actions`; it is 111) and it does not carry the Rust feature list. Checking the Rust list against the code at `d582511`: hybrid tiling/floating ✔, keyboard ✔, mouse workflows partial → **`wt/input2` completes M8 warp policy, sidebar volume swipe/hover, bottom-bar swipe/click-hold and hot corners, plus `wt/hints` aspect/snap** (title drag ✔ partial note: Super+right corner warp residual), start menu ✔, desktop bindings ✔, multi-monitor selection ✔ / configuration partial (X11 RandR apply only, Wayland/DRM no-op), tag system ✔ (focus handoff missing), overview partial (no restore/confirm), edge scratchpads ✔, drag onto tags ✔, Rio-like drawing ✔ (slop, local path + tool spawn), animations partial → `wt/anim2` adds border-width/framing/anchors to spawn/tag-slide/preview geometry (Rust has no opacity/scale animation), hover indicators bar-only (no outline), status markup ✔ (parsed; not rendered on either side), color indicators ✔ (single border colour, no focus-aware scheme).

---

**Wayland protocol partials wave update (branch `wt/proto3`, 2026-12-24, base `98edcdb`, Blood 0.0.22):**
The remaining protocol partials in this owner set are completed or reduced to explicit residuals:
- `ext_workspace_v1` runtime call sites are wired. `workspace_snapshot(CoreState)` builds the workspace snapshot from the selected monitor's tag template (count, active bits from `Monitor.selected_tags`, urgent bits from urgent clients' tag masks with scratchpad stripped, names from tag display labels incl. configured icons) and preserves the host's stable `tag-N` ids/group/output mapping. A default `Backend.sync_workspaces` method is called from `runtime/events.blood` state changes, and `WaylandBackend.sync_ewmh` also derives state/names on the startup/IPC/monitor tick path with hash-deduped updates, avoiding edits to `runtime/runtime.blood`/`runtime/loop.blood`. `activate` still commits to `NetCurrentDesktop`; `create_workspace`/`remove` behavior is unchanged and still tested. New pure tests cover active/urgent/name/icon snapshots; a native test switches tags and renames a tag through the runtime and verifies the ext-workspace host state/name via a fresh protocol client.
- `xdg-toplevel-drag-v1` now implements source reservation and invalid_source (duplicate reservation, selection use, reserved-source `set_selection`), `attach` with `toplevel_attached` and geometry-relative offsets, `destroy` with `ongoing_drag`, pointer-following surface relocation at `pointer - offset`, drag-target exclusion of the attached toplevel tree (the window underneath receives DnD enter), automatic detach on unmap/destroy/source loss/drag end, and final-position preservation on drop. Native roundtrip tests cover these paths and all four error constraints. Residual (honestly kept `[~]`): host-side positioning does not update the WM tiling/layout model (tiled dragged windows can be reconfigured back and are not promoted to floating/persisted); `xdg_toplevel.move`/`resize` request serial handling remains TODO.
- `wl_drm` and linux-dmabuf feedback v4 are implemented for the nested/headless environment. linux-dmabuf v4 emits default and per-surface feedback with format table, main device, render/transfer tranche (`flags=0`, all importable format/modifier pairs), and an optional first SCANOUT tranche with the 32-bit packed RGB subset when a scanout device is supplied (test-injected; production nested/headless has no KMS scanout device, so only render/transfer is emitted). `wl_drm` v2 is advertised only when the host actually opened a DRM node (not when headless/software has no accessible node); it emits device, unique format, and PRIME capability events, answers authenticate with authenticated, and creates dma-buf wl_buffers from `create_prime_buffer` through the shared import path (flink create_buffer/create_planar_buffer raise a protocol error). Native tests force-enable wl_drm with a synthetic device and seed deterministic linear formats so headless protocol checks exercise device/formats/auth/capabilities/prime buffer and feedback table/tranche ordering/lifetime without a GPU; existing import checks still cross-check every advertised format/modifier against EGL when available.
- XWayland XWM now interns and advertises `_NET_WM_MOVERESIZE` in root `_NET_SUPPORTED` and decodes `_NET_WM_MOVERESIZE` ClientMessages on X11 windows into `WM_CLIENT_MSG_NET_WM_MOVERESIZE` -> `ClientMsgKind.NetWmMoveresize` (signed root x/y, direction 0..8, button), forwarding to the existing runtime CSD edge-grip move/resize drag path (invalid directions/fullscreen ignored, button 0 -> left). Pure translation test added; the native nested XWayland EWMH test now sends `_NET_WM_MOVERESIZE`, observes the runtime drag state and cancels it.
- Verification: `blood check` ok; full VM picked=1333 executed=901 passed=901 refused=432 0 failures (exit 2); full native release under Xvfb picked=1333 executed=1321 passed=1321 refused=12 0 failures (exit 2); release build ok. Failing-before evidence (temporary behavior-disable, sources restored): disabling runtime workspace sync + sync_ewmh workspace path made the native workspace test fail at active state `1 != 4` after switching to tag 3; disabling xdg-toplevel-drag follow/position logic made the native drag test fail (`0 != 1`); disabling the wl_drm global creation made the native wl_drm test fail (`0 != 1`); disabling the XWM moveresize decode made the native XWayland test fail at `assert move_drag`.
- UX/hardware questions: (1) ext-workspace names use the tag display label (icon when `tags.show_icons` and an icon is set) on state events, while the EWMH-desktop tick fallback supplies plain tag names; should ext-workspace always use plain tag names or the bar display label at startup/rename too? (2) should dragging a tiled window via xdg-toplevel-drag promote it to floating/persist a floating rect (would require runtime/client-message integration beyond the allowed files)? (3) should nested hosts advertise `wl_drm` whenever a DRM node path exists even if the host itself could not open it, or keep the safe open-node-only condition used here? (4) keyboard `_NET_WM_MOVERESIZE` directions 9/10 and cancel 11 are ignored like X11 CSD edge grips; should keyboard moveresize be wired? Hardware: KMS scanout feedback tranche + real DRM-backend scanout device wiring, multi-plane KMS hardware paths and flink handles remain TODO(hw).

## Blood-only modules (reverse direction)

Line counts below are from the original `cfd004c` snapshot unless a row says
"Audit 2"; the modules have grown since (see the snapshot at the top of this
file). At `d582511` the host C was split into 28 non-generated `.c` files
(22,600 lines), and `x11_host.c` / `wayland_host.c` are now module families.

| Blood module | Lines | Note |
|---|---:|---|
| `backend/x11/x11.blood` + `x11_*.c` | 608 + C host family | Flat extern X11 host (connection, properties, grabs, Xft text/rect/image, bar/tray/overlay windows, RandR apply). FFI substrate for `backend/x11/`. |
| `backend/wayland/wayland.blood` + `wayland_*.c` | 1,806 + C host family | Nested compositor host + DRM entry points: globals, EGL/GLES2 composition, session lock, screencopy, clipboard/DnD, XWayland kernel (display reservation, XWM, shell association, clipboard bridge), dmabuf/syncobj. Replaces Smithay. |
| `services/dbus.blood` + `dbus_host.c` | 654 + 844 C | Flat libdbus host and message/iterator model; Rust uses zbus directly inside systray/portal. |
| `services/dbus_runtime.blood` | 758 (Audit 2) | Live tray + portal connections and a bounded per-tick pump. |
| `services/sni.blood` | 701 (Audit 2) | StatusNotifierItem model, pixmap decode, menu rows. Maps to `systray/status_notifier/*`. |
| `services/portal.blood`, `services/portal_backend.blood`, `services/portal_store.blood`, `services/portal_prompt.blood`, `services/portal_prompt_runtime.blood` | 668 + 1,434 + 307 + 255 + 511 | GlobalShortcuts **client** (state machine/calls) + **backend** (`impl.portal.desktop.instantwm` service, sessions/requests/signals/activation) + Rust-compatible shortcut persistence + pure approval prompt model + instantMENU approval/edit/conflict presenter over `Runtime.menu_process` (serialized with WM/tray menus, headless fallback). Key-grab/contested-grab residual (see shortcuts row). |
| `backend/drm/wayland_drm.blood` | 1,356 (Audit 2) | DRM/KMS session policy + backend layer (libseat/udev/libinput/GBM/atomic/VT, lid policy, input mapping). Hardware TODO(hw). |
| `backend/common/monitor_policy.blood` | 760 (`wt/monitors`) | Pure output/mirror/lid planning from `output_mirror.rs`, `monitor.rs`, `backend/output/lid.rs` and `backend/x11/randr/{policy,lid,mirror}.rs`. Called by X11, nested Wayland and DRM apply paths. |
| `runtime/backend.blood` | 195 (Audit 2) | The `Backend` effect service + `FakeBackend` + TextMetrics. Replaces the `WmCtx` dispatch seam. |
| `config/config_decode.blood` | 416 | Keybind decoding, default key tables, keysym table, binding merge. Maps to `config/keybind_config.rs` + `config/keybindings.rs`. |
| `ui/paint.blood` | 104 | Backend-neutral paint display list shared by bar scene and renderers. |
| `ui/status_source.blood` | 391 | Status command child, i3bar stream ingestion, click events, clock fallback. |
| `ipc/ctl.blood` + `ctl/` package | 900 + 35 | `instantwmctl` client parser/formatter and a separate `ctl` package entry. Replaces `src/bin/{instantwmctl.rs,ctl/}`. |
| `wm/desktop.blood` | 384 (Audit 2) | Desktop integration: exec/autostart, monitor hooks, persisted TOML edits, reload. Splits `startup/`, `hooks.rs`, `reload.rs`, `config/persist.rs`. |
| `ui/menu_ui.blood` | 212 | Native bar-rendered tray menu model/key routing and pointer row selection (`Menu.select_index`); WM-owned choosers are external instantMENU sessions built by `wm/menus.blood` and wired by `runtime/menu_runtime.blood`/`runtime/menu_process.blood` (Rust architecture). |
| `fuzz/*_tests.blood` | 1,110 | Property/fuzz suites for config decoding, IPC JSON, layout invariants and TOML/wire decoders; Rust uses cargo-fuzz + a hostile-client replay harness. |

---

## Next 10 things to port (ranked by user-visible importance, Audit 2 at `d582511`)

1. **~~Focus transaction layer~~ (landed on `wt/focus`, 2026-12-24)**: view changes, unmanage/manage, monitor switches/transfers, hide/show, scratchpad focus and modal updates route through `focus_resolve`/`finalize_view_change`; `last_client` tracks focus; `ffm_float`/trigger-aware hover policy is wired. Residual: root EWMH desktop property sync (H7), full overview state (H9), move-drop/snap (H4-H5).
2. **Move-drop destination policy and edge snap**: port `snap_window_to_monitor_edges`, `resolve_move_drop`, `complete_move_drop`, `handle_bar_drop`; give float/tiled/title drags one completion path; unify Super+client drags across backends and fix unreachable chords (H4-H6).
3. **~~X11 protocol wave~~ (landed on `wt/ewmh`, 2026-12-24)**: root/client EWMH props, `WM_STATE`, `WM_TAKE_FOCUS`, offscreen visibility transactions, focus-aware border schemes and X11 session environment (H7, H8, M14 X11 env) are implemented; residual X11 lid/RandR policy (H12).
4. **Overview state/restore**: save `window_order`/`restore_geometry`/`active_window`, commit tags on confirm, add card gestures and `follow_focus` (H9).
5. **~~Reload and config effect engine~~ (landed on `wt/config`, 2026-12-24)**: include-aware reload, status restart, keyboard/focus/metrics/theme side effects, runtime keys for colours/keyboard/input/monitors and ConfigEffect application; residual host seams: EWMH desktop props (H7), font rasterizer reload, cursor backend apply (input apply landed on `wt/inputapply`; keymap on `wt/keymap`). (H10, H11)
6. **~~Monitor application everywhere~~ (landed on `wt/monitors`, 2026-12-24)**: Wayland/DRM `apply_monitor_config`, X11 mirror/refresh/VRR/lid policy, hotplug metrics, bar destruction/reconfiguration and per-monitor `tag_slots` are implemented; residual: X11 CRTC scale (Rust parity), DRM hardware modeset/position/transform/scale TODO(hw), nested Wayland scene scaling/rotation, Wayland `mirror_fit` contain/cover (H12).
7. **~~Keyboard layout apply~~ (landed on `wt/keymap`, 2026-12-24)**: backend `set_keyboard_layout` (X11 `setxkbmap` argv; Wayland/DRM host keymap rebuild + `wl_keyboard.keymap` + WM keysym translation) instead of unconditional spawn; init on startup, reload and config runtime changes (H13).
8. **Wayland input completeness**: touch delivery/gesture/pointer emulation, tablet-v2, pointer gestures, input-method-v2, then remaining protocol globals (H14, M13) — partially landed on `wt/wlinput`; residual WM capture/hardware/detail gaps listed in the module row.
9. **Systray host completeness**: embedded watcher, `systray.menu_backend`/instantmenu, theme-first icons, XEmbed width reservation in bar (H15).
10. **Interaction polish**: menu action/presenter interception + tray pointer selection landed on `wt/menuptr` (M1), status-click mode reset (M9), action edge parity (M11), and pointer warp/sidebar/bottom-bar gestures/hot corners landed on `wt/input2` (M8; M2/M3 hints, M10 animations, M7 spawn env landed). Residual: Super+right client corner warp, touch bottom-bar gestures, other M8 UX questions noted in the wave update.

Honourable mentions: `logging.rs`; XDG GlobalShortcuts portal backend; `floating_edges_at` still a dead/placeholder helper (`snap_advance` is now wired on `wt/hints`); hostile-client fuzz harness. (`--print-config` full template and keysym parity landed on `wt/config`.) Full evidence and the repeatable scanner are in `docs/audits/RUST-PARITY-AUDIT-2.md`.

---

**Wave update (branch `wt/wltouch`, base `7d0c834`, Blood 0.0.22):** Completed the remaining Wayland input/gesture protocol integration:
- WM touch capture: `wayland_touch.c` defers WM-owned touch contacts and reports pending hit metadata through `WlInputHost` (`wmwl_touch_enable/pending_take/verdict`) to `WaylandInputPolicy` (`backend/wayland/wayland_input_policy.blood`), which feeds `Backend.touch_pending`/`touch_verdict` and `runtime/input.blood`'s `handle_touch_press`; captured contacts transport motion/release as pseudo pointer events (`WM_TOUCH_RELEASE_UP_CODE=251`, cancel `252`) through the existing drag/gesture state machines. Pure `touch_claim_route` tests and native `wmwl_test_touch_wm` cover client delivery vs bar/border claim, multi-touch `other_claimed`, pending/captured cancel, surface destroy, pseudo release codes; runtime tests cover border drag move/release persistence, cancel, client focus delivery and sidebar gestures. UX question documented: release focus stays with existing press-time/bar-title click policy; whether touch release should focus the drop target is left open.
- Tablet-v2 DRM/libinput wiring: `wayland_drm.c` maps libinput tablet devices/tools/pads to `wayland_tablet.c` host senders (type/caps, layout-confined axes, proximity/motion/tip/button/frame, pad enter/button/ring/strip/mode, device removal), plus parent forwarding gaps (group buttons/modes, pending proximity flush, pad enter dedupe/leave). Pure `backend/wayland/tablet_policy.blood` tests and native `wmwl_test_tablet_drm` injected path cross-check the C mapping helpers and protocol events. Hardware remains TODO(hw); installed libinput header lacks a dial getter (dial stays host-injected); `[[tablet_buttons]]` action dispatch is still unwired.
- xdg-toplevel-drag WM handshake: `wayland_desktop_ext.c` emits a `NetWmMoveresize` sentinel (direction `0x100`) carrying attach offsets and acknowledges mode 0/1/2 via `wmwl_toplevel_drag_ack`; `wm/touch.blood` (`xdg_toplevel_drag_start`/`finish_xdg_toplevel_drag`) starts `FloatDrag` or `TiledMoveDrag`, persists the floating rect on drop, reorders tiled targets, promotes free tiled drops to floating, and cancels cleanly on source loss/unmap; host direct relocation stays as fallback ack=0 and for unmanaged windows. `xdg_toplevel.move`/`resize` serials remain TODO.
- Verification: `blood check` ok; full VM picked=1458 executed=960 passed=960 refused=498 0 failures (exit 2); full native release under Xvfb picked=1458 executed=1446 passed=1446 refused=12 0 failures (exit 2); release build ok. Failing-before (temporary behavior disables, sources restored; log `/home/benjamin/stuff/.tmp/wltouch-failing-before.log`): setting `touch_wm_mode=0` failed `wayland WM touch handshake` at stage 1; setting `toplevel_drag_wm_enabled=0` failed `wayland xdg toplevel drag handshake` at stage 2; mapping PEN to the brush type failed `wayland DRM tablet translation` with `type=322` (expected 320).
