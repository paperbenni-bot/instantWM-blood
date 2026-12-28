# Readability audit — instantWM Blood port (Blood 0.0.22)

Date: 2026-12-24.

> Historical audit of the 0.0.22 tree. Current module ownership and
> static checks are documented in `AGENTS.md` and `docs/TESTING.md`; this file
> is archived. Scope: `instantwm/` (Blood + C hosts), `ctl/`, `scripts/`,
`docs/`, root docs. This was a first-pass readability/navigability audit with
safe mechanical renames, named constants, doc comments and contributor docs.
Behavior was kept identical; stable external identifiers (IPC JSON keys/commands,
TOML keys, CLI flags/actions, X11 atoms, Wayland interfaces, generated protocol
files, C ABI `wm_*`/`wmwl_*`/`wmdbus_*` symbols) were not renamed.

A second pass is required for the files reserved for concurrent agents:
`runtime/runtime.blood`, `runtime/mouse_runtime.blood`, `runtime/backend.blood`,
`backend/x11/x11_backend.blood`, `core/model.blood`, `core/startup.blood`,
`wm/manage.blood`, `wm/floating.blood`, `layout/arrange.blood`,
`ipc/ipc_server.blood`, `backend/wayland/wayland_backend.blood`, `backend/drm/wayland_drm.blood`,
`backend/wayland/wayland_tests.blood`, `x11_input.c`, `x11_host.h`, `wayland_input.c`,
`wayland_hostwin.c`, `wayland_host.h`, `wayland_tests.c`. Those files were read
and audited below but not edited in this pass.

**Second-pass update (branch `wt/readability2`, Blood 0.0.22):** the deferred
items that live in non-concurrently-owned files were completed; see section 6
for the exact changes, verification numbers, and the remaining items blocked
by the excluded files (`runtime/runtime.blood`, `runtime/mouse_runtime.blood`,
`ipc/ipc_server.blood`, `layout/layout.blood`, `layout/insertion_targets.blood`,
`backend/wayland/wayland.blood`, `backend/wayland/wayland_tests.blood`, `wayland_host.h`,
`wayland_*.c`, `ui/bar*.blood`).

## Verification (this worktree)

- `BLOOD_CC=clang-19 blood check --db …` → `ok: check`
- VM suite: `picked=1066 executed=750 passed=750 failed=0 skipped=0 refused=316`
  (exit status 2 is the normal refusal status).
- Native suite (`--release --engine native` under Xvfb):
  `picked=1066 executed=1054 passed=1054 failed=0 skipped=0 refused=12`
  (exit status 2, 0 failures).
- Release build: `ok: built instantwm.main -> instantwm`.

## 1. Summary of changes

| Area | Changed |
|---|---|
| Production Blood renames | 62 symbols/fields/params, ~670 occurrences across 18 files |
| Test fixture prefix renames | 16 test/bench files: `ft_`, `brt_`, `rtt_`, `ipt_`, `ib_`, `xt_`, `xrb_`, `drt_`, `hm_/HM_`, `mpt_`, `dm_/DM_`, `tm_/TM_`, `sd_/SD_`, `mt_write`, `mode_idx`, plus 4 private `fx_*` helpers and type/constant renames (`SdState`/`SdAct`/`SdModel`, `TmRelease`) — ~993 occurrences |
| `fx` local abbreviation | renamed to `effects` in allowed files (22 files, 210 occurrences) |
| C static helpers/types | 5 C files, ~314 occurrences (`ts_`/`Ts*`, `ws_`/`Ws*`/`WS_*`, `pos_*`, `xws_*`, `bar_at`, `pump`) |
| Named constants / magic numbers | Wayland layer indices, overview sort sentinel, monitor refresh tolerance, `TAG_BITS_MASK` expression; `ScopeMemoKey` fields renamed |
| Documentation | Added root `AGENTS.md`, `docs/CODEMAP.md`, this audit; updated `README.md` layout + contributor pointer, `instantwm/AGENTS.md`; added module/helper/field docs and fixed stale `*_host.c` references |
| Files touched | 66 tracked files (plus new docs) |

## 2. Blatant findings — FIXED

### 2.1 Cryptic production helpers / types / fields

Examples (old → new, occurrences at HEAD):

- `wm/actions.blood`: `ad` → `action_doc` (112); `win_view` → `view_selected_window_tags`;
  `follow_view` → `send_selected_to_previous_view`; `kb_layout_state` →
  `keyboard_layout_state`; `fx` locals → `effects`.
- `config/config_decode.blood`: `kb`/`kbn`/`kb_spawn`/`kb_args` →
  `make_keybind`/`keybind_named`/`keybind_spawn`/`keybind_args` (165 sites).
- `config/config.blood`: `hex6` → `parse_hex6_color`, `mix` → `mix_rgba`
  (param `wb` → `weight`), `accent` → `make_accent`, `scheme` →
  `make_color_scheme` (119 sites).
- `config/config_toml.blood`: `v_str/v_int/v_float/v_bool/v_array/v_table` →
  `value_*`; `inc_path_join/parent/normalize` → `include_path_*`;
  `scheme_from_table`/`rgba_from_table`/`*_set_from` → `*_from_toml` (73 sites).
- `wm/tags.blood`: `valid_mask` → `valid_tag_mask`, `mon_mut` →
  `monitor_index_of`, `mask_in` → `requested_mask`, `reset_sticky_to` →
  `reset_sticky_to_tag`.
- `wm/focus.blood`: `mon_of` → `monitor_of`, `visible_on` → `client_visible_on`,
  `center_of` → `rect_center`; added docs for `EdgePolicy` and `FfmMode`
  (focus-follows-mouse).
- `wm/rules.blood`: `pat_matches` → `pattern_matches`; documented
  `PendingTmpRule` as a temporary one-shot rule.
- `layout/layout.blood`: `ln_abs`/`ln_of` → `natural_log_abs`/`natural_log`;
  documented `Axis.Vertical` (vertical split line, children left→right),
  `FRect`, `aspect`, `ceil_sqrt`, `equal_run`, `two_run_preset`, `min_span_for`,
  `overlap_len`.
- `layout/insertion_targets.blood`: `fr_right/bottom/axis_start/axis_size` →
  `float_rect_*`, `cross_size` → `cross_axis_size`, `fmin/fmax` →
  `min_f64/max_f64`, `frect_of` → `to_float_rect`; `ScopeMemoKey { kind,a,b,c,d }`
  → `{ kind, owner, first_child, child_count, side_target }` with field-group
  docs; added a module header explaining scope/topology/float conventions.
- `backend/common/monitor_policy.blood`: `crop_mode` → `nearest_crop_mode`,
  `plan_index` → `planned_output_index`, `patch_enabled` →
  `monitor_patch_enabled`; named `REFRESH_MATCH_TOLERANCE_HZ`.
- `backend/x11/xwayland.blood`: `ascii_lower` → `ascii_tolower`, `class_prefix` →
  `class_name_has_prefix`; updated stale `wayland_host.c` refs to
  `wayland_xwayland.c`.
- `backend/x11/systray.blood`: `tray_from_c`/`tray_store_c`/`tray_c_place`/
  `tray_c_layout_place` → `tray_from_c_state`/`tray_store_c_state`/
  `tray_c_place_window`/`tray_c_layout_and_place` + bridge docs.
- `backend/wayland/wayland_commit.blood`: `commit_b2u` → `bool_to_flag`; documented
  `WmwlCommitSnapshot` field groups (`sx/sy/sw/sh` surface rect, `bw/bh` buffer
  size, `geo_*` window geometry).
- `backend/wayland/wayland_scene.blood`: named the layer-shell indices
  `SCENE_LAYER_BACKGROUND/BOTTOM/TOP/OVERLAY` (replaced magic `0..3` in
  `scene_surface_hit`); documented `sx/sy/sw/sh/bw/bh`; header updated to
  `bar_at_point`.
- `ui/bar.blood`: `BarHitSlot.idx` → `index` with field docs; `Widths` doc was
  already present.
- `ui/bar_runtime.blood`: `widths_index` → `widths_to_map`, `width_for` →
  `width_or_measure` (param `role` → `font_role`); documented `TitleSwap`.
- `ui/menu_ui.blood`: `menu_shift` → `shift_menu_selection`.
- `wm/desktop.blood`: `MonitorSnap` → `MonitorSnapshot`; test helper `mon_snap`
  → `monitor_snapshot_fixture`.
- `wm/menus.blood`: `client_of` → `client_by_window`,
  `layout_choice_menu_choice` → `layout_choice_to_menu_choice`.
- `wm/overview.blood`: magic `4294967295u32` → `UNTAGGED_SORT_KEY`.
- `core/types.blood`: `TAG_BITS_MASK = 2097151u32` → `(1u32 << 21u32) - 1u32`.
- `core/keyboard.blood` / `keyboard_layout.blood`: documented `MODKEY`,
  `LayoutState` (`swapescape` = Escape/Caps Lock swap), `layout_display`,
  `layout_same`.
- `services/dbus.blood`: documented the `iter_*` D-Bus iterator helpers.
- `backend/common/selection.blood`: documented the packed `XWL_SEL_*` C hook ABI codes.
- `backend/wayland/wayland.blood`: updated stale `wayland_host.c` references to the
  split `wayland_*.c` modules and `wayland_host.h`; already had a good header.
- `backend/x11/x11.blood`, `x11_tests.blood`: updated stale `x11_host.c` refs to
  `x11_host.h` / `x11_*.c`.

### 2.2 Cryptic test fixture prefixes

All renames were mechanical within allowed files:

| Old prefix/name | New | File(s) |
|---|---|---|
| `ft_state`, `FT_CONTENT` | `floating_fixture_state`, `FLOATING_CONTENT_RECT` | `wm/floating_tests.blood` |
| `brt_*` (8 helpers) | `bar_runtime_fixture_*` | `ui/bar_runtime_tests.blood` |
| `rtt_*` (16 helpers) | `runtime_fixture_*` | `runtime/runtime_tests.blood`, `runtime/mouse_runtime_tests.blood` |
| `mrt_*` | `mouse_fixture_*` | `runtime/mouse_runtime_tests.blood` |
| `ipt_*` | `ipc_fixture_*` | `ipc/ipc_server_tests.blood` |
| `ib_*` | `ipc_bench_*` | `bench/ipc_bench.blood` |
| `xt_*` (17 helpers) | `x11_fixture_*` | `backend/x11/x11_backend_tests.blood` |
| `xrb_*` | `roundtrip_fixture_*` | `bench/x11_roundtrip_tests.blood` |
| `drt_*` | `dbus_fixture_*` | `services/dbus_runtime_tests.blood` |
| `hm_*`, `HM_*` | `hover_fixture_*`, `HOVER_FIXTURE_*` | `runtime/hover_model_tests.blood` |
| `mpt_*` | `menu_fixture_*` | `runtime/menu_process_tests.blood` |
| `dm_*`, `DM_*` | `drag_fixture_*`, `DRAG_FIXTURE_*` | `runtime/drag_model_tests.blood` |
| `tm_*`, `TM_*`, `TmRelease` | `tag_fixture_*`, `TAG_FIXTURE_*`, `TagReleaseOutcome` | `runtime/tag_drag_model_tests.blood` |
| `sd_*`, `SD_*`, `SdState`/`SdAct`/`SdModel` | `scratchpad_fixture_*`, `SCRATCHPAD_FIXTURE_*`, `ScratchpadModelState`/`ScratchpadModelAction`/`ScratchpadModel` | `runtime/scratchpad_runtime_tests.blood` |
| `mt_write` | `write_test_file` | `main_tests.blood` |
| `mode_idx` | `make_drm_mode` | `backend/drm/wayland_drm_tests.blood` |
| private `fx_menu_outcome_name`, `fx_effect_name`, `fx_paint_item_name`, `fx_backend_event_name` | `menu_outcome_name`, `effect_name`, `paint_item_name`, `backend_event_name` | `test_fixtures_tests.blood` |
| local `fx` (effect lists) | `effects` | 22 allowed files (210 occurrences) |

### 2.3 C static helpers (trivial renames)

- `wayland_transient_seat.c`: `TsSeatRes` → `TransientSeatResource`,
  `TsState` → `TransientSeatState`, `g_ts` → `g_transient_seat`, `ts_*` →
  `transient_wl_seat_*` / `transient_seat_*`, local `ts` → `seat` (94 sites).
- `wayland_workspace.c`: `WsModelItem`/`WsGroup`/`WsHandle`/`WsAction`/`WsState`
  → `Workspace*`, `WmwlWsManager` → `WorkspaceManager`, `g_ws` →
  `g_workspace`, `ws_*` → `workspace_*`, `WS_*` constants → `WORKSPACE_*`
  (191 sites; exported `workspace_*`/`wmwl_workspaces_*` names unchanged).
- `wayland_xdg.c`: `pos_has_edge`/`pos_invert_x`/`pos_invert_y` →
  `positioner_*` (15 sites).
- `wayland_xwayland.c`: `xws_*` → `xwayland_surface_*` (8 sites).
- `wayland_core.c`: `bar_at` → `bar_at_point`, `pump` → `host_pump_events`
  (6 sites; comment in `wayland_dmabuf.c` updated).

### 2.4 Documentation / navigability

- New root `AGENTS.md`: ground rules (Blood conventions, stable identifiers,
  worktree/store hygiene), commands, first-read links, naming style.
- New `docs/CODEMAP.md`: accurate directory/module map, data flow
  (C host → `BackendEvent` → `Runtime.handle_event` → `Effect` →
  `Backend.apply`), service/host boundary table, test layout/engines/verify
  models, naming conventions and "how to change X" recipes (actions, config
  keys, IPC, backend effects, bar widgets, layout, C host ops, tests).
- Updated `README.md` Layout section (was flat/stale; now matches `core/`,
  `layout/`, `wm/`, `runtime/`, `backend/`, `ui/`, `ipc/`, `systray/`, C hosts)
  and added a contributor pointer.
- Updated `instantwm/AGENTS.md` to point at the root guide/CODEMAP and state the
  Blood conventions.
- Added module/helper docs where missing (see 2.1) and fixed stale references
  that pointed at pre-split `wayland_host.c` / `x11_host.c` in editable files.

## 3. Moderate findings — DEFERRED (reserved files, second pass)

All line numbers are at this worktree's current HEAD + readability changes
(untouched files keep their original lines).

### 3.1 Abbreviations and inconsistent terms in reserved Blood files

- `runtime/runtime.blood`: `fx` locals for effects (98 occurrences, e.g.
  lines 229/580/1028); `mon` (58), `c`/`cc` client locals; `bar_win_of`
  (line 647) returns a **monitor id**, misleading name → `monitor_of_bar_window`;
  `_fp` suffix on fingerprint helpers (lines 1486–1516) and
  `monitor_config_fp` (line 89) → `_fingerprint`; magic `4294967295i64`
  (line 1362, all-desktops sentinel) and `guard > 10000` (line 1734) need
  named constants.
- `runtime/mouse_runtime.blood`: `fx` (79), `geo` (59, e.g. `HoverResizeHit.geo`
  line 324 → `rect`), `mon` (195), `sel` (15); `bar_rect_of` (lines 1142–1144)
  duplicates `bar_top_rect`/`bar_bottom_rect`; `OVERLAY_MONITOR` sentinel
  (line 2685, u64 max) needs a doc comment; magic `4294967295u32` (line 3395)
  and `0.000000001` weight epsilon (lines 3160/3165) need named constants;
  `ffm_allows` / `FfmMode` (line 577) is focus-follows-mouse jargon.
- `runtime/backend.blood`: `apply(one: Effect)` service parameter (lines 64,
  194) → `effect`; `FakeBackend.next_bar: 1000` magic base (line 177);
  `ButtonBindTarget.ClientWin` (line 53) mixes `Client`/`Win`/`Window`
  vocabulary; `CURSOR_SB_V`/`CURSOR_SB_H` (lines 140–141) are unexplained
  (standard X11 `sb_v`/`sb_h` names; document or rename to
  `CURSOR_RESIZE_VERTICAL`/`HORIZONTAL`).
- `backend/x11/x11_backend.blood`: `HINT_US_POSITION`/`HINT_P_POSITION`/`HINT_P_*`
  (lines 549–558) are cryptic ICCCM `UserSize`/`ProgramSize` prefixes → e.g.
  `HINT_USER_POSITION`, `HINT_PROGRAM_*`; `WARN_BORDER_CAP`/`WARN_GRAB_CAP`
  (lines 161–162) are actually warn-once **slot indices**, not caps;
  `unpack_lo` (line 2054) → `unpack_low_u32`; repeated `4294967295u64` masks
  (lines 1978/1995/2054/2063/2072) → named `U32_MASK`; `geo` locals (22).
- `core/model.blood`: `Client.geo`/`old_geo` (lines 244–245) and
  `ScratchpadSnapshot.geo`/`old_geo` (217–218) use `geo` for `Rect`;
  `SavedFloatGeo` (line 202) → `SavedFloatingGeometry`; `Model.selected_mon` /
  `next_mon_id` (lines 787–788) use `mon`; `sel` params (16); `float_rebase_axis`
  (line 455) terse helper.
- `core/startup.blood`: `parse_cli` uses single-letter `a` (line 22);
  `BackendColors.for_theme` uses `bd` (line 109) for a colour array.
- `wm/manage.blood`: `WindowProps.geo` (line 25), local `cli` (line 56),
  `ident` (line 99), `fx0` (line 107), `fx` (6), `mon` (17).
- `wm/floating.blood`: `get_client`/`put_client`/`work_of`/`mon_rect_of`/
  `visible_content_of` (lines 10–66) are terse; `apply_snapshot(c, s)` (line
  376) uses `s` for `ScratchpadSnapshot`; `content_in`/`border_in` parameter
  suffix `_in` (lines 404, 454) is unclear; `edge_dim` (line 448) →
  `min_edge_size`; `fx` (8), `geo` (19), `mon` (19).
- `layout/arrange.blood`: `hinted_size(w_apply: bool, …)` (line 109) is an
  opaque boolean parameter → `apply_hints`; `z_in_layer(…, layer: u32)`
  (line 317) uses magic layer numbers; `sel` (24), `mon` (59), `geo` (3).
- `ipc/ipc_server.blood`: `persist_config_edits(cc: ConfigCommand, …)` (line
  415), `persist_keyboard_edits(kc: …)` (473), `persist_input_edits(ic: …)`
  (509) → `config_command`/`keyboard_command`/`input_command`; `PERSIST_UNSET`
  (line 313) is a NUL-prefixed delete sentinel (document/rename
  `PERSIST_DELETE_SENTINEL`); `fx` (56), `mon` (71), `geo` (13), `s`/`srv`/
  `mi`/`ci`.
- `backend/wayland/wayland_backend.blood`: `apply_wl_effect(…, one: Effect, …)`
  (line 35) → `effect`; `wl_create_bar` (line 84) namespace to revisit with
  the `wl_*` exports.
- `backend/drm/wayland_drm.blood`: `drm_augment` (line 214) → `drm_assign_augmenting_path`;
  `drm_cstr_less` (511), `drm_swap_fields` (523), `drm_not_mask` (690) are
  terse helpers; mostly well documented otherwise.
- `backend/wayland/wayland_tests.blood`: `wl_next_key_event`/`wl_inject_key_event`
  (lines 996/1013) → `wayland_*`; still uses shared `fx_state_default`/
  `FX_RECT_800` (lines 1038/1086/1128), which blocks the `fx_*` fixture rename.

### 3.2 Fixture / shared naming blocked by reserved files

- `fx_*` public fixtures in `test_fixtures_tests.blood` (387 occurrences across
  21 files; e.g. `fx_state`, `fx_add_title`, `FX_RECT_800`) are still cryptic.
  Deferred because `backend/wayland/wayland_tests.blood` (reserved) calls them; propose
  renaming to `fixture_*` / `FIXTURE_RECT_800` once that file is free. The file
  name `test_fixtures_tests.blood` is intentional (`_tests` suffix puts it in
  the test batch only) and is now documented in `docs/CODEMAP.md`.
- `wl_*` exports in `backend/wayland/wayland.blood` (`wl_scale_len`, `wl_paint_argb`,
  `wl_buffer_draw_mode`, `wl_create_bar`, …) are used by reserved
  `backend/wayland/wayland_backend.blood`, `backend/drm/wayland_drm.blood`, `backend/wayland/wayland_tests.blood`; propose
  `wayland_*` in the second pass.
- `FRect` → `FloatRect`: used in reserved `runtime/mouse_runtime.blood` (8
  occurrences), so only helper names were clarified here.
- `kbd_active` (core_state field) and `FfmMode` (focus/config type) are used in
  reserved `ipc/ipc_server.blood` / `runtime/mouse_runtime.blood`; kept names,
  added docs.
- `PendingTmpRule` / `pending_tmp_*` / `tmp` rule fields cross
  `core_state.blood`, `config.blood`, `rules.blood`, `ipc.blood` and reserved
  `ipc_server.blood`/`runtime.blood`; rename to `PendingTemporaryRule` in a
  second pass.
- `WmwlCommitSnapshot` / `WmwlSceneItem` fields `sx/sy/sw/sh/bw/bh` and
  `WmwlEvent` `mode`/`data[4]` are `@repr(C)` ABI mirrors of
  `wayland_host.h`; field names were documented, not renamed (renaming requires
  C + header + native tests together).

### 3.3 C host reserved files

- `wayland_host.h`: abbreviated fields in `WmwlHost` (`layer_kbd_id`/
  `xwl_kbd_id` lines 936/938, `ev_head`/`ev_tail` 946, `pk_code`/`pk_pressed`
  954–955, `vptr_axis` 996, `ft_text`/`ft_icon` 1015–1016, `xwl` 1025) and
  `WmwlProps`/`WmwlSurface` `min_w/max_w` etc.; magic caps (`WM_EVENT_CAP`
  1024, `WM_MAX_BARS` 16, `WM_NOMATCH_CPS` 64) are named but undocumented in
  places. `WmwlEvent` `x/y/w/h` overloading is documented at lines 130–133.
- `wayland_input.c`: `x11_mods_mask_ref`/`x11_mods_decide` (lines 24/39) use
  the short `_ref`/`_decide` convention (reference implementation vs hook
  wrapper) — document or rename to `_reference`/`_apply_hook`.
- `wayland_hostwin.c`: `cursor_put`/`cursor_line`/`make_cursor_pixels`
  (lines 108/112/133) and `host_kb_*`/`host_ptr_*` abbreviations; readable in
  context but could be `cursor_put_pixel`, `draw_cursor_line`, `host_keyboard_*`,
  `host_pointer_*`.
- `wayland_tests.c` (4167 lines): test helper prefixes `st_` (server test),
  `tc_` (toplevel client), `tdm_` (dmabuf), `tin_` (input) at lines 59/282/
  1779/2319 are opaque; propose `server_test_*`, `toplevel_client_*`,
  `dmabuf_test_*`, `input_test_*` in a second pass.
- `x11_input.c`: `fetch_keymap`/`fetch_modmap`/`keysym_of` (lines 14/42/58)
  are terse but local; `keysym_of` → `keysym_for_code`.
- `x11_host.h`: `WmEvent` `x/y/w/h` overloading is already documented
  (lines 130–134); stable `wm_*` ABI names unchanged.

### 3.4 Structural / long-function observations

- Largest Blood files (many responsibilities per file, though headers exist):
  `runtime/mouse_runtime.blood` (3761 lines), `runtime/runtime.blood` (2155),
  `ipc/ipc_server.blood` (2117), `backend/x11/x11_backend.blood` (2092),
  `backend/wayland/wayland.blood` (1965), `ui/bar.blood` (1785),
  `layout/insertion_targets.blood` (1779; header added).
- Long functions worth splitting only with behavior-focused tests in a second
  pass: `Runtime.handle_event` (`runtime/runtime.blood:297`),
  `Runtime.run` (`:1676`), `IpcServer.route_command`
  (`ipc/ipc_server.blood:1493`), `paint_snapshot` (`ui/bar.blood:1507`),
  `insertion_candidates` (`layout/insertion_targets.blood:1321`), and
  `handle_event`'s many inline event arms.
- Some `*_tests.blood` files have no header comment (e.g.
  `config/config_tests.blood`, `layout/layout_tests.blood`,
  `core/keyboard_layout_tests.blood`, `core/types_tests.blood`); add a
  one-line scope comment when touching them.
- `wayland_workspace.c` contains two duplicated lines (`if (hd == NULL)` and
  `g->resource = gres;` in `workspace_handle_create`/`workspace_manager_bind`);
  harmless but worth cleaning in the second pass.
- No remaining unexplained magic bitmasks were found in allowed files after
  naming the layer indices, overview sort key, refresh tolerance and tag mask;
  `backend/x11/x11_backend.blood`'s event masks are commented, and
  `backend/common/selection.blood`'s packed hook codes are now documented.

## 4. Deferred rename proposal checklist (second pass)

Status in section 6; `DONE` = in allowed files, `PARTIAL`/`BLOCKED` = needs an
excluded concurrent file.

1. `DONE (except two)`: shared `fx_*` fixtures → `fixture_*` /
   `FIXTURE_RECT_1920` everywhere except `fx_state_default` and `FX_RECT_800`
   (called by excluded `backend/wayland/wayland_tests.blood`); the file name
   `test_fixtures_tests.blood` was kept.
2. `DONE (allowed files)`: `fx` locals → `effects` (including `fx2..fx4` and
   `_fx` test locals), `mon`/`mon2` → `monitor`/`updated_monitor`, `sel` →
   `selected_tags`/`selection`/`selector` (context-dependent), `geo` locals →
   `geometry`/`monitor_rect` (struct fields such as `Client.geo`, wire fields
   and `Wmwl*` untouched). Reserved runtime/ipc_server/bar/layout/wayland
   files still have their old locals.
3. `DONE (allowed files)`: `ALL_DESKTOPS_SENTINEL`, `ALL_DESKTOPS_U32`,
   `DEFAULT_REFRESH_MILLIHZ`, `PLACEHOLDER_WINDOW_ID`, `SCROLL_FACTOR_SCALE`;
   `bar_win_of`/`option_*_fp`/remaining sentinels live in excluded
   `runtime/runtime.blood` and `runtime/mouse_runtime.blood`.
4. `DONE (allowed files)`: `arrange.blood` `w_apply` → `apply_hints`;
   `floating.blood` helpers renamed (`floating_client_by_window`,
   `store_client`, `work_area_for_client`, `monitor_rect_for_client`,
   `visible_content_for_client`, `min_edge_size`, `snapshot` param);
   `backend/wayland/wayland_backend.blood` `one` → `effect`. `ipc_server.blood` params are
   excluded.
5. `DONE`: `backend/x11/x11_backend.blood` `HINT_USER_*`/`HINT_PROGRAM_*`,
   `WARN_SLOT_BORDER_CAP`/`WARN_SLOT_GRAB_CAP`, `unpack_low_u32`/
   `unpack_high_u32`, shared `U32_MASK`/`U64_MAX`, `WM_HINTS_URGENCY`.
6. `PARTIAL`: `FfmMode` → `FocusFollowsMouseMode` done; `FRect` →
   `FloatRect`, `PendingTmpRule` → `PendingTemporaryRule`, `kbd_active` →
   `active_keyboard_layout_index` blocked by excluded files.
7. `PARTIAL`: `apply_wl_effect` → `apply_wayland_effect` and the local
   `backend/wayland/wayland_backend.blood` `wl_*` helpers → `wayland_*` done; `wl_*` exports
   in excluded `backend/wayland/wayland.blood` and `backend/wayland/wayland_tests.blood`
   remain.
8. `BLOCKED`: C reserved files (`wayland_host.h`, `wayland_input.c`,
   `wayland_hostwin.c`, `wayland_tests.c`, `x11_input.c`) were not touched;
   all `wm_*`/`wmwl_*`/`wmdbus_*` ABI names and `@repr(C)` layouts are stable.
9. `BLOCKED`: structural splits of the largest runtime/IPC/bar/insertion
   functions were not mixed with mechanical renames.

## 5. Stable identifiers explicitly preserved

- IPC JSON field/command names and response shapes (`ipc/ipc.blood`).
- Config TOML keys/sections and `--print-config` output (`config/config.blood`,
  `config_toml.blood`, `core/startup.blood`).
- CLI flags and named action strings (`wm/actions.blood`, `ipc/ctl.blood`,
  `core/startup.blood`).
- X11 atom names (`x11_*.c`, `backend/x11/x11_backend.blood`) and Wayland protocol
  interfaces (generated `*-protocol.c/.h` untouched).
- C ABI/export names (`wm_*`, `wmwl_*`, `wmdbus_*`, `@c_symbol`, `@c_fn`
  names) and `@repr(C)` field layouts.
- Serialized enum/wire strings (e.g. `ActiveMode.name`, `LayoutCommand.name`,
  `WindowProtocol`/`WindowState` JSON values, Wayland event/role constants).

## 6. Second pass — completed and remaining (branch `wt/readability2`)

Second-pass work was done only in files not owned by the concurrent
W6/protocol agents. Nothing was changed in `runtime/runtime.blood`,
`runtime/mouse_runtime.blood`, `ipc/ipc_server.blood`, `layout/layout.blood`,
`layout/insertion_targets.blood`, `backend/wayland/wayland.blood`,
`backend/wayland/wayland_tests.blood`, `ui/bar.blood`, `ui/bar_runtime.blood`,
`backend/wayland/wayland.blood`, `wayland_host.h`, any `wayland_*.c`,
`docs/architecture/PROTOCOLS.md`, or `docs/notes/TECH-DEBT.md`.

### 6.1 Completed in allowed files

- Shared fixtures: 25 `fx_*`/`FX_*` fixture symbols renamed to `fixture_*` /
  `FIXTURE_RECT_1920` (556 occurrences across 28 test/bench/fuzz files,
  including definitions and all internal uses in `test_fixtures_tests.blood`).
  `FX_RECT_800` and `fx_state_default` were intentionally kept because excluded
  `backend/wayland/wayland_tests.blood` still calls them. Local fixture/helper names
  were cleaned too (`bar_runtime_fixture_blit_x`, `effects_have_unfocus`,
  `hover_effects`/`press_effects`/`release_effects`/`nav_effects`/
  `cancel_effects`, `move_effects`/`cursor_effects`/`sticky_effects`/
  `remove_effects`/`hide_effects`/`show_effects`, `hidden_effects`,
  `x11_fixture_monitor`, `rt_monitor`, `effects1..effects4`).
- Locals/parameters: `fx` → `effects` in all allowed files (including
  tests/bench/fuzz); `mon` → `monitor`, `mon2` → `updated_monitor`; `sel` →
  `selected_tags`/`selection`/`selected_window`/`selector`/`selected_slot`/
  `active_window`; local `geo` → `geometry`/`rect`/`monitor_rect`/
  `geometry_len` (struct fields such as `Client.geo`, `WindowProps.geo`,
  `ScratchpadSnapshot.geo`, `HoverResizeHit.geo` and all wire fields were
  kept). Applied across `wm/*`, `core/*`, `layout/arrange.blood`,
  `layout/layout_manager.blood`, `backend/x11/x11_backend.blood`,
  `backend/x11*.blood`, `backend/wayland/wayland_backend.blood`,
  `backend/wayland/wayland_commit.blood`, `backend/systray*.blood`,
  `backend/x11/xwayland.blood`, `backend/drm/wayland_drm.blood`, `config/config_runtime.blood`,
  `session.blood`, `core/keyboard.blood`, `systray/icon_theme.blood`, and all
  allowed tests/bench/fuzz files.
- Types/helpers/constants:
  - `FfmMode` → `FocusFollowsMouseMode` (25 occurrences in `wm/focus.blood`,
    `config/config.blood`, `config/config_runtime.blood` and focus/hover tests).
  - `SavedFloatGeo` → `SavedFloatingGeometry`; `float_rebase_axis` →
    `rebase_saved_float_axis`.
  - `backend/x11/x11_backend.blood`: `HINT_US_*`/`HINT_P_*` → `HINT_USER_*`/
    `HINT_PROGRAM_*`, `WARN_BORDER_CAP`/`WARN_GRAB_CAP` →
    `WARN_SLOT_BORDER_CAP`/`WARN_SLOT_GRAB_CAP`, `unpack_lo`/`unpack_hi` →
    `unpack_low_u32`/`unpack_high_u32`, repeated masks → shared `U32_MASK`/
    `U64_MAX`, `WM_HINTS_URGENCY`; `apply(one)` → `apply(effect)`.
  - `backend/wayland/wayland_backend.blood`: `one` → `effect`, `apply_wl_effect` →
    `apply_wayland_effect`; local `wl_*` helpers → `wayland_*`
    (`wayland_border_index`, `wayland_paint_border`,
    `wayland_repaint_all_borders`, `wayland_apply_keyboard_layout`,
    `wayland_set_colors`, `wayland_apply_effect_tracked`,
    `wayland_create_bar`), with callers in `backend/drm/wayland_drm.blood` updated.
  - `backend/drm/wayland_drm.blood`: `drm_augment` → `drm_assign_augmenting_path`,
    `drm_cstr_less` → `drm_cstr_less_than`, `drm_swap_fields` →
    `drm_swap_cstr_fields`, `drm_not_mask` → `drm_invert_mask`; `one` →
    `effect`; `DRM_ACCEL_SPEED_SCALE`, `LID_STATE_UNKNOWN`,
    `DEFAULT_REFRESH_MILLIHZ`.
  - `layout/arrange.blood`: `w_apply` → `apply_hints`; named z-order layers
    (`Z_LAYER_*`, `Z_LAYER_COUNT`), transient depth constants, docs.
  - `wm/floating.blood`: `get_client`/`put_client`/`work_of`/`mon_rect_of`/
    `visible_content_of` → `floating_client_by_window`/`store_client`/
    `work_area_for_client`/`monitor_rect_for_client`/
    `visible_content_for_client`; `apply_snapshot` snapshot param;
    `content_in`/`border_in` → `content_area`/`border_width`; `edge_dim` →
    `min_edge_size`; edge/default-scratchpad named constants.
  - `wm/manage.blood`: `cli` → `parent_client`, `ident` → `identity`, `fx0` →
    `promotion_effects`, `fx` → `rule_effects`, desktop sentinel →
    `ALL_DESKTOPS_SENTINEL`; local `geo` → `rect`.
  - `core/types.blood`: shared `U32_MASK`, `U64_MAX`, `ALL_DESKTOPS_U32`,
    `DEFAULT_REFRESH_MILLIHZ`, `MAX_APPROX_TEXT_BYTES`; `core/model.blood`:
    `ALL_DESKTOPS_SENTINEL`; `core/startup.blood`: named border colour codes
    and `OPAQUE_ALPHA`; `parse_cli` `a` → `arg`.
  - `wm/actions.blood`: `PLACEHOLDER_WINDOW_ID` for the tree-swap sentinel.
  - `runtime/backend.blood` (small cleanups): `apply(one)` → `apply(effect)`,
    `FAKE_BAR_ID_BASE`, documented `CURSOR_SB_V`/`CURSOR_SB_H`.
  - Added missing header comments to the eight test files that lacked them.
  - Fixed stale `wayland_host.c` references in `backend/wayland/wayland_backend.blood`
    and `backend/drm/wayland_drm.blood` to the split C modules / `wayland_host.h`.
- Docs: updated `docs/CODEMAP.md` (`FocusFollowsMouseMode`,
  `apply_wayland_effect`, fixture naming note) and this audit.
- Size: 73 Blood files touched (plus 2 docs); aligned word-level token diff
  counts 2,650 identifier/literal token replacements across 159 distinct
  old→new token pairs (includes the 556 fixture occurrences; not counting
  added doc comments/constants).

### 6.2 Verification (this worktree, base 60808bb test set)

- `BLOOD_CC=clang-19 blood check --db …` → `ok: check`
- VM suite: `picked=1241 executed=845 passed=845 failed=0 skipped=0 refused=396`
  (exit status 2, normal refusal status).
- Native suite (`--release --engine native` under Xvfb):
  `picked=1241 executed=1229 passed=1229 failed=0 skipped=0 refused=12`
  (exit status 2, 0 failures).
- Release build: `ok: built instantwm.main -> instantwm`.

### 6.3 Remaining deferred (blocked by excluded files)

- `FRect` → `FloatRect`: still used by excluded `layout/layout.blood`,
  `layout/insertion_targets.blood`, `runtime/mouse_runtime.blood` (and
  `layout/insertion_targets_tests.blood`).
- `PendingTmpRule` → `PendingTemporaryRule` and `pending_tmp_*` helpers:
  still referenced by excluded `ipc/ipc_server.blood` (and runtime).
- `kbd_active` → `active_keyboard_layout_index`: still referenced by excluded
  `ipc/ipc_server.blood` and `backend/wayland/wayland_tests.blood`.
- `fx_state_default` / `FX_RECT_800` fixture names and
  `backend/wayland/wayland_tests.blood`'s `wl_next_key_event`/`wl_inject_key_event`:
  excluded test file still calls the legacy names.
- `runtime/runtime.blood` (excluded): `bar_win_of` → `monitor_of_bar_window`,
  `option_*_fp`/`monitor_config_fp` → `*_fingerprint`, `4294967295i64`
  all-desktops sentinel, `guard > 10000`, remaining `fx`/`mon`/`mon2`/`sel`/
  `geo` locals.
- `runtime/mouse_runtime.blood` (excluded): `fx`/`mon`/`mon2`/`sel`/`geo`
  locals, `bar_rect_of` duplicate, `OVERLAY_MONITOR` doc, `0.000000001`
  weight epsilons, `4294967295u32`.
- `ipc/ipc_server.blood` (excluded): `persist_*_edits` `cc`/`kc`/`ic`
  parameters, `PERSIST_UNSET` → delete sentinel doc/name, remaining
  `fx`/`mon`/`sel`/`geo` locals.
- `backend/wayland/wayland.blood` (excluded): `wl_*` policy exports
  (`wl_scale_len`, `wl_paint_argb`, `wl_buffer_draw_mode`, …) still queued
  for a `wayland_*` split; `ui/bar_runtime.blood` still has `mon`/`sel`/`geo`
  locals; `layout/insertion_targets.blood` `one` locals.
- `ffm_allows` name kept (called from excluded `runtime/runtime.blood`,
  `runtime/mouse_runtime.blood`, and allowed tests); only the type was renamed.
- `ButtonBindTarget.ClientWin` kept (used by excluded runtime/mouse_runtime).
- C reserved files (`wayland_host.h`, `wayland_input.c`, `wayland_hostwin.c`,
  `wayland_tests.c`, `x11_input.c`) and structural splits of the large
  runtime/IPC/bar/insertion functions were not touched (items 8–9).
