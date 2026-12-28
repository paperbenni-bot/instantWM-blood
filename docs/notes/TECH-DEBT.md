# TECH-DEBT — instantWM Blood port

> Historical snapshot (2026-12-23). The working-tree warnings and line
> counts below describe that revision; see `docs/audits/DX-AUDIT.md` for the current
> developer-experience pass and remaining follow-ups, and `docs/CODEMAP.md`
> for the current module map.


Audit of `/home/benjamin/stuff/instantWM-blood` (working tree, 2026-12-23).
Read-only audit: nothing but this file was written. One `blood check` was run.

Sources read: `instantwm/**` (Blood + C), `ctl/`, `docs/`, `README.md`,
`STATUS.md`, `docs/architecture/PARITY.md`, `docs/audits/C-AUDIT.md`, `docs/notes/PERF-NOTES.md`, `docs/notes/FOOT-NOTES.md`,
`docs/architecture/PROTOCOLS.md`, plus the Rust original at `/home/benjamin/stuff/instantWM` for
reference.

## Working-tree snapshot (read this before assigning work)

- `blood check` is **currently red**, and it is not a baseline failure:
  `instantwm/runtime/mouse_runtime.blood:1051:37` rejects
  `tag_drag_motion(mut d, …)` (`cannot_mutate_immutable_borrow`). That file is
  being edited by another agent. Re-run `blood check` after that agent lands
  before treating any wave's gate as meaningful.
- Other agents are concurrently editing: `layout/insertion_targets*`,
  `runtime/mouse_runtime*` + `runtime/*`, `wayland_input/xdg/desktop/extra/host.h`,
  `backend/wayland/wayland.blood`. Waves below avoid those paths until W6.
- Sizes measured now (they move while agents work):
  - Blood production: **34,842 lines** in 54 non-test files; Blood tests:
    **20,144 lines** in 57 `*_tests.blood` files.
  - C hosts (hand-written): **21,413 lines**; generated Wayland protocol C/H:
    ~34,600 lines (`56,019` total C/H).
  - 111 `.blood` source files outside the build store (54 non-test +
    57 test files).

## Scoreboard

Counts of distinct findings in this report (long-function items counted
separately):

| Category | Clusters | Notes |
|---|---:|---|
| 1. Duplication | **14** | 2 exact algorithm copies, 16 copied test oracles, 231-FFI mirror types |
| 2. Modeling smells | **11** | 5 window orderings per monitor, 7 confirmed dead fields/functions groups |
| 3. Hacks / workarounds | **9** | 371 `let _ =`, 42 broad catches, 243 `??`, 33 TODO markers |
| 4. Long files / functions | **20 files / 10 functions** | 10 Blood+C functions ≥ 100 lines, worst 537 |
| 5. Test debt | **8** | `ref_*` oracle copies, only 4 files use `FakeBackend`, 6 property tests total |
| 6. Structural | **10** | 4 real module cycles, 3 god modules, 231 flat externs |

### Top 10 by priority = Risk × (6 − Effort)

| # | ID | Item | R | E | Score |
|---:|---|---|---:|---:|---:|
| 1 | D7 | Scratchpad geometry/windows implemented twice; the copies already diverge | 4 | 1 | **20** |
| 2 | H6 | `Model.move_client_to_monitor` ignores `attach_client` failure and returns success | 4 | 1 | **20** |
| 3 | D3 | 16 `ref_*` functions in `insertion_targets_tests` are exact copies of the code under test | 4 | 2 | **16** |
| 4 | D6 | Two TOML persist pipelines (desktop.blood vs ipc_server.blood) with two concurrency guards | 4 | 2 | **16** |
| 5 | M6 | Fixed-capacity Copy arrays silently drop entries on overflow (borders, grabs, bars) | 5 | 3 | **15** |
| 6 | H4 | Magic all-ones tag masks / 1920×1080 fallbacks instead of named constants | 3 | 1 | **15** |
| 7 | D5 | C text-raster helpers copied between `x11_draw.c` and `wayland_bar.c` (4 pairs) | 3 | 2 | **12** |
| 8 | M5 | `Effect` mixes process and window effects, carries a dead variant, and 2 backend-dependent ones | 3 | 2 | **12** |
| 9 | H2 | Broad `catch { _ => … }` and `??` fallbacks hide real errors | 4 | 3 | **12** |
| 10 | T5 | Property testing covers layout/paint only; `ClientMode`, scratchpad and focus state machines have none | 4 | 3 | **12** |

Runners-up at 12: D11 (`drm_apply_effect` duplicates `WaylandBackend.apply`),
M10 (`OVERLAY_MONITOR` sentinel), T4 (timing budgets).

Scoring convention: **Risk** 1–5 (5 = silent data loss / user-visible bug),
**Effort** 1–5 (1 = <1 h local edit, 5 = ABI/design change), **Score =
Risk × (6 − Effort)** (25 = fix now, cheap).

---

## 1. DUPLICATION

### D1. `monitors_replace_at` / `clients_replace_at` and the 123 take/replace sites
- `instantwm/core/model.blood:911-929` defines two byte-identical loops over
  `Vec<Monitor>` and `Vec<Client>` (differ only in element type).
- **123 call sites** total: **95 production**, 28 test
  (`mouse_runtime 19, actions 15, tags 13, model 10, runtime 7, layout_manager 7,
  ipc_server 6, focus 4, bar_runtime 3, overview 2, manage 2, floating 2,
  core_state 2, desktop 1, arrange 1`).
- 85 of the production sites are **outside `model.blood`** (26 `clients_replace_at`,
  59 `monitors_replace_at`): `mon.clients = clients_replace_at(std.mem.take(mut mon.clients), ci, c)`
  is an ownership mutation that bypasses `Model.add_client`/`remove_client`
  invariants (stack, z-order, selected, focus_history). Examples:
  `ipc/ipc_server.blood:1012,1027,1186`, `wm/floating.blood:23`,
  `wm/tags.blood:119,162,173`, `wm/focus.blood:141`.
- No generics exist in this codebase (`fn foo<T>` count: 0), so the two functions
  cannot be merged into one generic today; the higher-value fix is a single
  `Model.update_client(win, f)` / `Model.update_monitor(id, f)` entry point that
  owns the take/replace and the invariant bookkeeping, then convert sites.
- **R4 E4 → 8**, wave W2 (free files) then W6 (busy files).

### D2. `tag_raw(tag_single(x))` and the vacuous `TagMask`
- **143 occurrences** of `tag_raw(tag_single(…))` (14 production, 129 tests);
  165 `tag_raw(` total; 200 `tag_single(1)` total.
- `TagMask` is declared `u32 where self >= 0` (`core/types.blood:81`) — a
  vacuous refinement that accepts every u32. It is used **only** in helper
  signatures in `types.blood` (17 references); **no struct field anywhere is
  typed `TagMask`** (Client.tags, Monitor.tag_set, PerTagState keys, IPC
  WindowInfo.tags, Rule.tags, bar snapshot fields are all raw `u32`).
- `tag_raw` is identity (`types.blood:85`), so every call is ceremony that
  suggests a conversion that never exists.
- Same family: `tag_single` returns 0 for out-of-range (`types.blood:91-93`),
  `tag_number_of_single` returns 0 (`:111`), `tag_all_bits()` returns 32 bits
  (`:87`) while `tag_all(21)` returns 21 bits (`:101`), and `SCRATCHPAD_TAG: u32 = 20`
  (`:74`) is itself unused and numerically ambiguous next to
  `SCRATCHPAD_MASK = 1 << 20` (the mask is bit 20, i.e. tag number 21).
- **R2 E3 → 6**, wave W6 (touches every busy file).

### D3. `insertion_targets_tests` re-implements the code under test
Sixteen functions in `instantwm/layout/insertion_targets_tests.blood` are exact
copies (normalized body equality) of functions in
`instantwm/layout/insertion_targets.blood`:

`ref_edge_band_plan_index`, `ref_edge_band_position`, `ref_rect_intersection`,
`ref_nearest_target_index`, `ref_sat_add`, `ref_directional_coordinate`,
`ref_frect_of`, `ref_rect_contains_rect`, `ref_node_fingerprint`,
`ref_layout_fingerprint`, `ref_split_required_size`, `ref_swap_windows`,
`ref_swapped`, `ref_edge_scopes`, `ref_best_target_in_direction`,
`ref_insert_at_scope_edge` (last four are 0.85–0.95 Jaccard, not exact).

A differential test against a copy of the implementation can only catch drift
between the copy and the original when one is edited; it cannot catch a bug
present in both. It also doubles the maintenance cost of the most complex file
in the tree. The seeded tests at `verify_tests.blood:755,763` do the same thing.

- **R4 E2 → 16**, wave W6 (file is owned by another agent).

### D4. `BarList` vs `WlBarList` (and other fixed-capacity twins)
- `instantwm/backend/x11/x11_backend.blood:145-170` and
  `instantwm/backend/wayland/wayland.blood:216-240` define the same
  `{ wins: [u32; 16], count: u64 }` type with identical `empty`, `contains`,
  `push` bodies.
- The same shape repeats in `GrabState` (`x11_backend:178`, keys `[u64; 1024]`,
  buttons `[u64; 64]`), `PendingUnmaps` (`:225`), `ManagedWins` (`:272`),
  `BorderState` (`:1421`, 512 entries + 512-bit `colored`), `GeoState` (`:1492`),
  and the Wayland bar list used by `backend/drm/wayland_drm.blood`.
- **R2 E1 → 10**, wave W3 (X11 half) / W6 (Wayland half).

### D5. C helper duplication across the two rasterizers
| Helper | X11 | Wayland |
|---|---|---|
| `utf8_next` | `x11_draw.c:14` | `wayland_bar.c:47` |
| `role_for_cp` (Nerd-Font PUA ranges) | `x11_draw.c:52` | `wayland_bar.c:59` |
| `nomatch_contains` | `x11_draw.c:119` | `wayland_bar.c:184` |
| `nomatch_add` | `x11_draw.c:126` | `wayland_bar.c:191` |
| `cstr_arg` | `x11_core.c:31` | `wayland_core.c:74` |
| `host_handle` | `x11_core.c:25` | `wayland_core.c:16` |

The two `utf8_next` implementations differ in strictness (U+FFFD + validation
vs `'?'`), so the same invalid bytes render differently on X11 and Wayland.
`docs/audits/C-AUDIT.md §5 S6–S9` already flags this. A shared `host_text_util.c/.h` (still
C, not touching the busy `wayland_host.h`) removes 6 copies.
- **R3 E2 → 12**, wave W3.

### D6. Two TOML persist pipelines
- `instantwm/wm/desktop.blood:234 persist_config_edit` (set only) +
  `:261 persist_checked` (read → compare → `write_atomic`).
- `instantwm/ipc/ipc_server.blood:335 apply_persist_edits` (set **and** delete) +
  `:354 persist_write_checked` (same read/compare/write, removal-aware).
The IPC version is a superset; desktop's copies differ only by the delete branch
and the shared guard is duplicated verbatim (two chances to fix a race bug).
- **R4 E2 → 16**, wave W1 (both files free).

### D7. Scratchpad logic implemented twice (already drifted)
- `instantwm/ipc/ipc_server.blood:1037 ipc_scratchpad_windows` is an exact copy
  of `instantwm/core/model.blood:829 Model.scratchpad_windows` (the model
  version is **dead**, 0 callers).
- `instantwm/ipc/ipc_server.blood:1161 ipc_scratchpad_rect` re-implements
  `instantwm/wm/floating.blood:392 regular_scratchpad_rect`, but with the
  percentage/content-area validation dropped and the height minimum clamped by
  **`min_w`** (`2*border+1` derived from width) instead of its own value. The
  comment at `ipc_server:1159` claims floating “only exposes the fixed 50x60
  variant”, which is false — `regular_scratchpad_rect` takes percentages.
- **R4 E1 → 20**, wave W1.

### D8. Output compaction implemented twice
`instantwm/backend/common/monitor_policy.blood:430 compact_automatic_positions` and
`instantwm/backend/drm/wayland_drm.blood:359 drm_compact_layout` are the same insertion-sort
by `(rect.x, name)` + left-to-right cursor packing, over two different structs
(`PlannedOutput` vs `DrmPlacement`). ~30 lines each.
- **R2 E2 → 8**, wave W1.

### D9. Numeric-helper sprawl
| Kind | Implementations |
|---|---|
| saturating i32 add | `insertion_targets.blood:284 sat_add`, `backend/drm/wayland_drm.blood:287 drm_sat_add_i32` (identical) |
| abs | `mouse_runtime.blood:20 i32_abs`, `:2559 f64_abs`, `insertion_targets.blood:124 i64_abs`, `layout.blood:477 ln_abs`, `ipc_server.blood:909 ipc_abs_diff`, `icon_theme.blood:38 icon_absolute` (different meaning) |
| clamp | `types.blood:364 clamp_i32`, `:413 clamp01`, `insertion_targets.blood:117 clamp_f64`, `bar.blood:489 bar_clamp_i32`, `:493 bar_clamp_non_negative`, `icon_theme.blood:497 icon_clamp_size`, `backend/wayland/wayland.blood:956 wl_scale_clamp`, `mouse_runtime.blood:2555 clamp_weight_min`, `:1333 title_clamp_geometry` |
| Rect→FRect | `mouse_runtime.blood:2484 frect_of_rect`, `insertion_targets.blood:95 frect_of`, plus `layout.blood:136 FRect.to_rect` |

A single `geom.blood` (clamp/abs/sat/frect conversions) would remove ~10 copies.
- **R2 E2 → 8**, wave W4 (several files are busy now).

### D10. Three layers of mirror structs for Point/Rect/Screen/Event
| Concept | C host | Blood extern | Core |
|---|---|---|---|
| Point | `WmPoint` (`x11_host.h:72`), `WmwlPoint` (`wayland_host.h:188`) | `WmPoint` (`backend/x11/x11.blood:116`), `WmwlPoint` (`backend/wayland/wayland.blood:169`) | `Point` (`types.blood:29`) |
| Rect | `WmwlRect` (`wayland_host.h:192`) | `WmwlRect` (`backend/wayland/wayland.blood:175`), `WmGeometry` (`backend/x11/x11.blood:122`) | `Rect` (`types.blood:38`) |
| Screen | `WmScreen` (`x11_host.h:66`) | `WmScreen` (`backend/x11/x11.blood:109`), `WmwlScreen` (`backend/wayland/wayland.blood:163`) | `Size` |
| Event | `WmEvent` (`x11_host.h:136`), `WmwlEvent` (`wayland_host.h:171`) | `WmEvent` (`backend/x11/x11.blood:185`), `WmwlEvent` (`backend/wayland/wayland.blood:111`, 13 fields vs X11's 17) | `BackendEvent` (`backend.blood:26`) |

The C ABI needs its own layout, but the Blood mirror structs are pure copies of
the C ones and are converted field-by-field anyway; at least `Point`/`Rect`
could be converted once at the extern boundary instead of existing 3×.
- **R2 E3 → 6**, wave W6.

### D11. `drm_apply_effect` duplicates `WaylandBackend.apply`
`instantwm/backend/drm/wayland_drm.blood:889-931` matches the same 13 window effects with
the same `WlHost.*` calls as `instantwm/backend/wayland/wayland_backend.blood:50-96`.
The DRM version can simply call a shared `apply_wl_effect(handle, one)`; the
only difference is which handle is threaded. Both also carry the three
unreachable process arms (see M5).
- **R3 E2 → 12**, wave W4.

### D12. Config is wired in four independent switchboards
`EffectiveConfig` has **116 `pub` fields** (`config/config.blood:502`). The same
key set is handled again in:
1. `config/config_toml.blood:119 apply_config_entries` — **537 lines**, 109
   literal-key reads (`get_str/get_int/...`), ~14 comment-delimited sections;
2. `config/config_runtime.blood:34 config_get_runtime` (~59 match arms) and
   `:114 config_apply_runtime` (~65 arms), plus `:217 config_list`;
3. `core/startup.blood:66 config_template` (the generated TOML);
4. `ipc/ipc.blood:120 MonitorConfig` + `ipc/ipc_server.blood:803 ipc_merge_monitor_patch`
   + `config/config.blood:374 MonitorCfgPatch` (three representations of the
   same monitor fields; `vrr` is `Option<bool>` in one and `Option<str>` in
   another, losing `"auto"`).

Adding one config field requires up to 5 coordinated edits; a miss is silent
(the key is simply unknown at runtime). A single declarative key table
(section, field, type, getter, setter) driving all four would be the real fix.
- **R4 E4 → 8**, wave W2.

### D13. 7 px/byte text fallback written twice
`instantwm/ui/bar.blood:636` (`text.len() * 7`, overflow guard `> 2147483647`)
and `instantwm/runtime/backend.blood:105` (`(n * 7).to_i32()`, guard
`> 306783378`). Same approximation, two guards, two places to keep in sync.
- **R1 E1 → 5**, wave W1.

### D14. `Monitor.visible_content_rect` is a copy of `Monitor.work_rect`
`instantwm/core/model.blood:615-626` and `:628-639` compute the same rect:
`shows_bar` already includes `!has_real_fullscreen_visible`, so
`if shows_bar && !suppressed` at `:632` is just `if shows_bar`. Both also
re-scan every client for fullscreen (`has_real_fullscreen_visible` is called
twice in `visible_content_rect`, once directly and once through `shows_bar`).
They are used in different call paths (layout vs scratchpad), so the copy is
invisible until one is changed. Make `visible_content_rect` call `work_rect`
(or delete one) and cache the fullscreen scan.
- **R2 E1 → 10**, wave W1.

---

## 2. MODELING SMELLS

### M1. Five overlapping window orderings per monitor, none validated
`Monitor` (`core/model.blood:507-539`) holds `clients: Vec<Client>` (ownership),
`stack: Vec<u32>`, `z_order: Vec<u32>`, `selected: Option<u32>`,
`focus_history: Map<u32, Vec<u32>>`; `Model` adds a global `focus_history: Vec<u32>`.
That is six orderings of the same windows, each maintained by hand
(`retain`/`push`/`vec_without`). Nothing checks that ids in `stack`/`z_order`/
`focus_history` still exist in `clients`: a stale id is only prevented by the
handful of paths that remember to clean all of them (`detach_client:931-955`).
The Rust original has the same model, but the port's direct `mon.clients =`
writes (26 outside model.blood) make it easier to desync.
- **R5 E4 → 10**, wave W6. Cheap first step: a debug `Model.invariants()` called from tests.

### M2. Dead fields and functions (confirmed by zero call/read sites)
| Symbol | Where | Evidence |
|---|---|---|
| `Runtime.exiting` | `runtime.blood:12,98` | never read |
| `CoreState.last_client` | `core_state.blood:46,73` | never written; `focus_last` always sees None |
| `CoreState.pending_hides` | `core_state.blood:49` | never pushed; only removed from (3 sites) |
| `CoreState.overview_saved_view` | `core_state.blood:61,152` | write-only; read only by `overview_tests.blood:177`; duplicates `Monitor.overview.saved_tags` |
| `Monitor.bottom_indicator_win` | `model.blood:531,553` | never assigned, only compared to 0 |
| `NO_WINDOW` | `model.blood:19` | 0 uses |
| `ActiveMode.is_transient` | `core_state.blood:23` | always false (`false` in both arms), 0 callers |
| `ClientMode.tiled()` | `model.blood:52` | identical to `default()` (`:48`) |
| `Model.record_client_geometry` | `model.blood:1034` | 0 callers; the live copy is inline at `ipc_server.blood:1000-1012` |
| `Model.scratchpad_windows` | `model.blood:829` | 0 callers; copy is `ipc_server:1037` (D7) |
| `percent_or`, `Rect.total_width/height` | `types.blood:20,44,45` | 0 callers |
| `toggle_view_tag_idx`, `tag_cell_drawn` | `wm/tags.blood`, `wm/actions` | 0 callers |
| `pending_prune_launches` | `wm/rules.blood` | 0 callers |
| `drm_apply_lid_policy` | `backend/drm/wayland_drm.blood:852` | 0 callers; lid policy is unit-tested but never wired (the backend never reads `drm_lid_state`) |
| `config_value_is_valid_number` | `config/config_runtime.blood:7` | 0 callers |
| `services/dbus.blood get_property/get_all_properties/dbus_on_method`, `services/sni.blood fetch_item/watcher_registered_items/sni_register_host` | | 0 callers |

- **R2 E1 → 10**, wave W1 (except the Runtime fields, which need W6 because `runtime.blood` is busy).

### M3. `Runtime` is a 31-field god struct
`runtime/runtime.blood:6-65`: core state + 5 mutually exclusive gesture Options
(`tag_drag`, `title_drag`, `tiled_move`, `tiled_resize`, `slop`) + 4 hover
fields (`hover_win`, `hover_offer`, `resize_hover_origin`, `bar_hover`) + 3 menu
fields (`tray_menu`, `tray_menu_owner`, `pending_tray_menu`) + animations,
overlays, D-Bus, IPC, status, tray and monitor fingerprint.
`hover_win` (11 refs) overlaps `hover_offer` (78 refs, authoritative), and the
five gesture Options are a de-facto enum that every handler tests separately.
Suggested split: `InputState { gesture: Option<Gesture>, hover: HoverState, last_mods, last_cursor }`,
`MenuState`, keeping `state: CoreState`, `animations`, `dbus`, `status_source`,
`ipc_server` as they are.
- **R3 E4 → 6**, wave W6.

### M4. `CoreState` holds runtime/UI concerns
`core/core_state.blood:41-65` contains `ipc_status_text`, `status_click_events`
(a manual mirror of `StatusSource.click_events`, synced at `runtime.blood:1542`),
`kbd_active`, `config_errors`, `overview_saved_view`. Only 3 CoreState fields are
ever mutated directly by the runtime (`ipc_status_text`, `status_click_events`,
`pending_hides`), which is the tell: they belong to the runtime or to a small
`UiState`, not the pure WM state.
- **R2 E2 → 8**, wave W6.

### M5. `Effect` mixes process effects, window effects and a dead variant
`core/model.blood:1052-1069`: 16 variants.
- Process-level: `Spawn`, `ShellSpawn`, `SetActiveMode` (3) — intercepted by
  `runtime.blood:182 apply_effects` before the backend sees them.
- Window-level: the other 13.
- `SetActiveMode` is emitted (`wm/actions.blood:207`, `runtime.blood:1389`) and
  consumed by **nobody**: `apply_effects` does nothing (`runtime.blood:194`) and
  all three backends have a dead arm (`x11_backend:1173`,
  `wayland_backend:92`, `wayland_drm:924`).
- `WarpPointer` and `SetUrgency` are not backend-neutral: Wayland cannot warp
  (`wayland_backend:18,70`) and has no urgency protocol (`:85`).
Suggestion: split `enum Effect { Window(WindowEffect), Process(ProcessEffect) }`,
drop `SetActiveMode` or implement it, and make unsupported window effects an
explicit capability of the backend instead of silent no-ops.
- **R3 E2 → 12**, wave W4.

### M6. Fixed-capacity Copy arrays with silent truncation
Backend state must stay `Copy` to live in `std.cell.Cell`, so collections are
fixed arrays with a `count` and drop on overflow without an error:
- `BarList` 16 (`x11_backend:145`) / `WlBarList` 16 (`wayland:216`),
- `GrabState` 1024 keys / 64 buttons (`x11_backend:178`),
- `BorderState` 512 entries + 512-bit colour set (`x11_backend:1421,1492-1510`),
- `GeoState` (`:1492`), `ManagedWins` (`:272`), `PendingUnmaps` (`:225`),
- 15 other `[…; 16]` arrays in production Blood.
`BorderState.set` does `if b.count < 512 { … }` and silently ignores the
window otherwise; `BarList.push` is documented “no-op at capacity”. With many
clients or monitors this loses borders/grabs invisibly.
- **R5 E3 → 15**, wave W3 (X11) / W6 (Wayland).

### M7. Backend state in `std.cell.Cell` globals
55 uses of `std.cell.Cell` in production, concentrated in `backend/x11/x11_backend.blood`
(40), `backend/drm/wayland_drm.blood` (9), `backend/wayland/wayland_backend.blood` (6). The layer has no
mutable state, so every counter, list and cache is a `Cell` read/modify/set
sequence; the `BorderState.set`-style functions then both take `mut` and return
the value (M11). This is the main source of the take/replace verbosity.
- **R3 E4 → 6**, wave W6.

### M8. `Option<bool>` tri-states and stringly-typed IPC variants
`Option<bool>` appears for `PerTagState.show_bar` (`model.blood:474`),
`InputCfgPatch.tap/natural_scroll/left_handed` (`config.blood:358-363`),
`OutputCfgPatch.enable/vrr` (`:380-381`) and `MonitorConfig` (IPC). In IPC the
same values become strings (`vrr: Option<str>` at `ipc.blood:129`), so `"auto"`
is representable on the wire but not in `MonitorCfgPatch.vrr: Option<bool>`; the
merge at `ipc_server.blood:832` has a comment admitting it. Parsing is also
lossy: `ipc_server.blood:1412-1415` maps `tap`/`natural_scroll`/`left_handed`
with `Option<bool>.Some(value == "true")`, so any typo silently means false.
- **R2 E2 → 8**, wave W2.

### M9. `size_hints` + `size_hints_valid`
Both `Client` (`model.blood:218-219`) and `WindowProps` (`manage.blood:19-20`)
carry `size_hints: SizeHints` next to `size_hints_valid: bool`. `SizeHints.empty()`
already exists, so `Option<SizeHints>` expresses the same state without a
parallel flag that can disagree with the struct.
- **R2 E1 → 10**, wave W1.

### M10. `OVERLAY_MONITOR` sentinel
`runtime/mouse_runtime.blood:2038` defines `OVERLAY_MONITOR: u64 = u64::MAX`.
Overlay preview/path/grab windows are created through
`Backend.create_bar(OVERLAY_MONITOR, rect)` (`mouse_runtime:2832,2857,2911`,
`runtime.blood:728`) and the X11 backend special-cases the id
(`x11_backend:1155`). A `Backend.create_overlay(rect)` method (or a
`BarOwner { Monitor(u64), Overlay }` enum) removes the sentinel from 7 sites.
- **R3 E2 → 12**, wave W4 (needs `runtime.blood`/mouse_runtime → W6 for call sites).

### M11. Functions that take `mut` and return the value
7 production functions mutate a `mut` parameter and still return it, forcing
`x = x.foo(...)` at every call site:
`mouse_runtime.blood:1034 tag_drag_motion`, `ipc/ctl.blood:351 MonitorField.apply`,
`backend/x11/x11_backend.blood:1492 BorderState.set`, `:1511 BorderState.mark_colored`,
`:1556 GeoState.set`, `core/keyboard_layout.blood:99,106 LayoutState.cycle_next/prev`.
- **R1 E1 → 5**, wave W1 (x11/ctl) and W6 (mouse_runtime).

---

## 3. HACKS / WORKAROUNDS

### H1. 371 swallowed results in production Blood
`let _ = …` count excluding tests and vendored deps: **371**.
Breakdown: `XcbHost` 74, `WlHost` 45, `DbusHost` 46, `std.sys.Stdio` 10,
`let _ = try` 25, other 171. Per file: `wm/actions.blood` 42,
`backend/x11/x11_backend.blood` 41, `backend/drm/wayland_drm.blood` 35, `runtime.blood` 32,
`backend/wayland/wayland_backend.blood` 29, `backend/x11/systray.blood` 25,
`runtime/mouse_runtime.blood` 21, `services/sni.blood` 18, `services/dbus_runtime.blood` 18,
`services/portal.blood` 16, `ipc_server.blood` 15, `main.blood` 12, `services/dbus.blood` 11.
The host functions return `int` status (52 X11 host functions, 85 Wayland ones
return a status), so `let _ = XcbHost.configure(...)` is a silently ignored
failure. Some are legitimately fire-and-forget, but nothing distinguishes them.
Suggested rule: host calls that can fail get `if X != 1 { log_once(...) }` or an
explicit `let _ =` with a comment; everything else uses the returned value.
- **R5 E4 → 10**, wave by-file across W1–W6.

### H2. Broad `catch { _ => … }` and `??` defaults
- 155 `catch` blocks total; **42** are `catch { _ => … }` (discard the error).
- **243** `??` fallbacks, e.g. `ipc_server.blood:1410`
  `std.num.parse_f64(value) ?? 0.0` (a bad number becomes 0),
  `arrange.blood:95 borders.lookup(c.win) ?? 0`.
- `main.blood` alone has 12 `let _ =` (e.g. `main.blood:212` font load, `:308`
  the top-level `run` catch that turns every IoError into exit 0).
The last one is the most consequential: `main.blood:308-310` swallows the
session error and returns success.
- **R4 E3 → 12**, wave W1/W2 (main/config/ipc), rest later.

### H3. Test-only code in the production binary
- `instantwm/wayland_tests.c` (**2,757 lines, 169 functions**) is listed
  unconditionally in `package.blood:11 c_sources`; `wayland_host.h:1004-1202`
  declares ~48 `wmwl_test_*` entry points and `backend/wayland/wayland.blood:1109-1210`
  declares them as `WlHost` externs. `wmwl_selftest` and the per-feature test
  clients are linked into every release build.
- `ipc_server.blood:1763` gates the `TestCommand` IPC surface on
  `INSTANTWM_TEST=1` (documented at `:1440`), which is the correct pattern. The
  C test host has no such gate.
- `runtime/backend.blood:122-169` defines `FakeBackend`/`FakeBackendLive` in a
  production module (used by only 4 test files).
- **R2 E3 → 6**, wave W6 (touches busy `wayland_host.h`/`backend/wayland/wayland.blood`).

### H4. Magic numbers instead of named constants
- **`1920×1080` fallback** in 9 production sites: `runtime/backend.blood:141,142,161`,
  `wm/floating.blood:58,60,62`, `core/core_state.blood:135,142`,
  `ui/bar_runtime.blood:23`.
- **All-ones masks** instead of `tag_all(count)`: `4294967295u32` appears 14× in
  production (`mouse_runtime:2842`, `runtime:1206`, `x11_backend:655,1249,1476,1493,1539,1548,1557`,
  `overview:45`, `manage:188`, `desktop:299,304`, `ctl:29`); `2097151u32` in
  `floating.blood:345` and `types.blood:98,103`.
- Capacities `16/32/64/256/512/1024/2048` scattered as literals (M6).
- `86400000` max tmp-rule timeout (`ipc_server.blood:664`), `65407` NumLock
  keysym (`keyboard.blood:150`).
- **R3 E1 → 15**, wave W1 (free files), W6 (`mouse_runtime:2842`).

### H5. Theme colours hardcoded in backends
`BAR_BG_PIXEL/BORDER_PIXEL` (`backend/x11/x11_backend.blood:56,60`),
`WL_BAR_BG_PIXEL/WL_BORDER_PIXEL` (`backend/wayland/wayland_backend.blood:25,29`, reused by
`backend/drm/wayland_drm.blood:895`), and `menu_ui.blood:323` (`0x1E1E2E`).
The comments say it: “the Backend interface does not carry the colour scheme
yet”. Changing theme leaves borders/menus catppuccin. Needs a small Backend
API extension (`set_colors` or a `Theme` in `grab_bindings`-style init).
- **R3 E3 → 9**, wave W4.

### H6. Swallowed failure that turns into a false success
`core/model.blood:1009`: `let _ = attach_client(...)` inside
`move_client_to_monitor`, which then returns
`Some(ClientTransferOutcome { … })` unconditionally. If the attach ever fails
(a duplicate win or unknown monitor introduced by a future change), the client
is detached from its source and dropped while callers believe the transfer
succeeded.
Fix: `if !attach_client(...) { return .None }` or `?? return .None`.
- **R4 E1 → 20**, wave W1.

### H7. Ad-hoc environment surface
13 env vars read from Blood + 9 from C: `WAYLAND_DISPLAY`, `DISPLAY`, `HOME`,
`XDG_CONFIG_HOME`, `XKB_DEFAULT_{LAYOUT,VARIANT,OPTIONS}`, `SEAT`, `NO_COLOR`,
`CLICOLOR`, `INSTANTWM_{TEST,SOCKET,SOCKET_BIND,AUTOSTART,DRM_NODE,NESTED_DEBUG}`,
`XCURSOR_{THEME,SIZE}`. `INSTANTWM_SOCKET` has two spellings of the same concept
(`INSTANTWM_SOCKET` in ipc.blood, `INSTANTWM_SOCKET_BIND` in ipc_server), and
`INSTANTWM_PERF_PUMP` is documented in `docs/notes/PERF-NOTES.md:86` but **does not exist
in the code** (0 hits).
- **R1 E1 → 5**, wave W1 (docs) / W4 (env cleanup).

### H8. Documentation drift (stale claims a maintainer will trust)
- `STATUS.md:34` says “63-method flat `XcbHost`”; `backend/x11/x11.blood` now
  declares **75**.
- `STATUS.md:78` says “259 pass on the VM engine; 285 natively”; the tree has
  **1,348** `test` blocks in 57 test files (some native-only, some seeded, but
  the numbers are an order of magnitude apart).
- `backend/drm/wayland_drm.blood:928-966` still contains a commented-out “Wiring into
  main.blood (NOT changed by this backend; exact lines needed)” block; main.blood
  has since been wired (`main.blood:227-247`).
- `docs/audits/C-AUDIT.md` line counts no longer match the tree: `wayland_tests.c` 2,689 →
  2,757; `wayland_host.h` 1,261 → 1,279.
- `docs/notes/PERF-NOTES.md:86` references `INSTANTWM_PERF_PUMP`, absent from the code.
- **R1 E1 → 5**, wave W1 (docs only).

### H9. Tautological branches
- `core/types.blood:46`: `if r.w >= 0 { r.w / 2 } else { r.w / 2 }`.
- `core/model.blood:542`: `if tags.is_empty() { tag_single(1) } else { tag_single(1) }`
  (also ignores `tags` entirely for `tag_set`).
- `core/core_state.blood:23-25`: `match { .PlacementSession => false, _ => false }`.
All three are dead conditionals that suggest a missing distinction.
- **R2 E1 → 10**, wave W1.

TODO/FIXME/HACK inventory (all sources): **13 in Blood** (`wayland_drm 4`,
`wayland_backend 4`, `systray 2`, `wayland 1`, `monitor_policy 1`, plus 1 in
`wayland_drm_tests`), **20 in C/H** (`wayland_drm.c 4`, `wayland_xdg.c 3`,
`wayland_surface.c 3`, `wayland_hostwin.c 3`, `wayland_host.h 2`,
`wayland_desktop.c 2`, others 1 each). The marker count is low because most
known gaps live in STATUS.md/PROTOCOLS.md instead of next to the code.

---

## 4. LONG FILES AND FUNCTIONS

### L0. Top 20 files by lines (`.blood` and hand-written `.c/.h`; generated protocol files excluded)

| # | File | Lines |
|---:|---|---:|
| 1 | `runtime/mouse_runtime.blood` | 3,133 |
| 2 | `wayland_tests.c` | 2,757 |
| 3 | `ipc/ipc_server.blood` | 2,106 |
| 4 | `runtime/runtime.blood` | 1,900 |
| 5 | `wayland_xwayland.c` | 1,866 |
| 6 | `layout/insertion_targets.blood` | 1,800 |
| 7 | `ui/bar.blood` | 1,784 |
| 8 | `runtime/mouse_runtime_tests.blood` | 1,748 |
| 9 | `backend/x11/x11_backend.blood` | 1,577 |
| 10 | `backend/wayland/wayland_tests.blood` | 1,576 |
| 11 | `wayland_drm.c` | 1,459 |
| 12 | `backend/x11/x11_backend_tests.blood` | 1,362 |
| 13 | `ipc/ipc_server_tests.blood` | 1,305 |
| 14 | `wayland_host.h` | 1,279 |
| 15 | `backend/wayland/wayland.blood` | 1,264 |
| 16 | `wm/actions.blood` | 1,211 |
| 17 | `config/config_toml.blood` | 1,196 |
| 18 | `runtime/runtime_tests.blood` | 1,158 |
| 19 | `wayland_desktop_ext.c` | 1,115 |
| 20 | `backend/drm/wayland_drm.blood` | 1,082 |

(21 is `core/model.blood`, 1,074; the largest generated file,
`protocols/xdg-shell-client-protocol.h`, is 2,381 but is not hand-written.)

### L1-L10. Functions ≥ ~100 lines

| ID | Function | Lines | Suggested split |
|---|---|---:|---|
| L1 | `config_toml.blood:119 apply_config_entries` | 537 | one `apply_<section>` per the existing 14 `// ---- section ----` comments (fonts, window, bar, layout, tags, focus, animations, cursor, systray, keyboard, input, monitors, rules, exec/hooks/status, tablet, keybinds) |
| L2 | `backend/x11/x11_backend.blood:825 monitor_apply_requests` | 505 | separate CRTC matching, mode selection, request diff/commit (it already has `requests_are_current`, `free_crtc_offer`, `crtc_extent` helpers) |
| L3 | `wm/actions.blood:625 execute_named` | 316 | dispatch groups by the existing comments: lifecycle/focus, layout, tags, scratchpad, config, spawn, mouse |
| L4 | `ipc/ipc_server.blood:1522 route_command_at` | 269 | one `route_<family>` per nested match (`Monitor`, `Window`, `Tag`, `Scratchpad`, `Keyboard`, `Config`, `Input`, `PendingTmpRule`, `Test`), mirroring `handle_query`'s already-flat structure |
| L5 | `ipc/ipc.blood:306 IpcRequest.new` | 263 | per-command constructors or a JSON decode helper table |
| L6 | `backend/wayland/wayland.blood:1012 mime_pick` | 253 | MIME matching vs priority ranking; `mime_matches` is already separate |
| L7 | `ipc/ctl.blood:67 ctl_parse` | 252 | one parser per command family (`ctl_parse_monitor`, `ctl_parse_window`, …) |
| L8 | `ipc/ipc.blood:68 socket_path` | 238 | path selection vs live-socket probing vs suffix search |
| L9 | `runtime/runtime.blood:250 handle_event` | 231 | one handler per `BackendEvent` variant (several already exist: `handle_button_press`, `handle_motion`, `handle_client_message`) |
| L10 | `runtime/runtime.blood:1443 run` | 181 | poll-fd setup, post-poll housekeeping (status/IPC/reload/monitor/dirty flags), and the loop itself |

C side, over 110 lines: `x11_core.c:192 wm_poll_event` (296),
`wayland_surface.c:392 surface_commit_req` (160),
`wayland_tests.c:1906 wmwl_test_input_protocols` (148),
`wayland_tests.c:118 wmwl_selftest` (129), `x11_randr.c:150 wm_randr_outputs` (114),
`wayland_drm.c:974 drm_handle_input` (110).

Also large: `layout/insertion_targets.blood:583 edge_scopes` (180),
`layout/arrange.blood:112 arrange_monitor` (160),
`wm/manage.blood:65 manage_client` (159),
`config/config_decode.blood:142 default_keybinds` (156),
`backend/drm/wayland_drm.blood:889 drm_apply_effect` (194, see D11),
`backend/common/monitor_policy.blood:233 plan_outputs` (197).

---

## 5. TEST DEBT

### T1. Copied oracles (same as D3)
16 `ref_*` functions are exact copies of the code under test; the seeded
differential tests (`verify_tests.blood:755,763`) compare against them too.
See D3 for the list. **R4 E2 → 16**, wave W6.

### T2. Duplicated fixtures across the 57 test files
No shared test-support module exists, so each file rebuilds the same fixtures:
- `select` helper duplicated in `runtime_tests rtt_select`,
  `ipc_server_tests ipt_select`, `bar_runtime_tests brt_select` (identical);
- `config` helper: `ipc_server_tests ipt_config` = `bar_runtime_tests brt_config`;
- `has_rect`: `bar_tests bt_has_rect` = `bar_runtime_tests brt_has_rect`;
- monitor fixture: `ipc_tests sample_monitor` = `bench/ipc_bench ib_monitor`;
- window fixture: `ipc_tests sample_window` ≈ `bench/ipc_bench ib_window`;
- `floating_tests ft_add/ft_select/ft_contains/ft_has_focus` =
  `core_state_tests cs_add/cs_select/...`;
- tray fixture: `sni_tests tray_item_with_pixmap` ≈ `bar_runtime_tests brt_tray_item`;
- fuzz `pick`: `cf_pick` = `pf_pick` = `if_pick` across three fuzz files;
- `setup_model` (`wm/core_tests`) ≈ `action_state` (`wm/actions_tests`).
A `test_support.blood` (or a test-only module, if the build can express one)
with model/monitor/client builders would remove >20 copies. **R3 E3 → 9**, wave W5.

### T3. Most tests bypass the event loop and the FakeBackend
Only **4** test files use `FakeBackend`/`FakeBackendLive`, while **10** files
require a real `XcbHost`/`WlHost` (native, Xvfb/weston):
`runtime_tests`, `x11_backend_tests`, `wayland_tests`, `xwayland_tests`,
`systray_tests`, `wayland_input_tests`, `wayland_drm_tests`, `menu_ui_tests`,
`bench/x11_roundtrip_tests`, `bench/wayland_roundtrip_tests`.
The event loop (`runtime.blood:1443 run`) has no VM test at all: VM tests call
handlers directly. Coverage gap: poll/dirty/reload/monitor reconciliation.
**R3 E3 → 9**, wave W5.

### T4. Timing budgets and sleeps
- Hard ns/alloc budgets in `bench/events_bench_tests.blood:23-28`
  (`EB_BUDGET_*` six constants) asserted at `:117-134`; comments themselves admit
  “shared machine … catches order-of-magnitude regressions, not noise”.
- Round-trip ceilings `n <= 110` in `bench/wayland_roundtrip_tests.blood:33,58,59`
  and `bench/x11_roundtrip_tests.blood`.
- 4 × 5 ms sleeps in wait loops (`x11_backend_tests:847`, `xwayland_tests:202,237`,
  `status_source_tests:213`).
These are flake generators under the current shared-machine load (5 concurrent
builds today). Suggested: mark as `bench` suite only, or assert only when a
`--strict-perf` env is set, and keep functional asserts unconditional.
**R3 E2 → 12**, wave W5.

### T5. Property-test coverage is thin
`verify.property` appears **6 times**, all in `layout/verify_tests.blood` (4),
`layout/verify_border_tests.blood` (1), `ui/verify_paint_tests.blood` (1). There
are **0** `prop` declarations. None cover `ClientMode` presentation transitions
(`model.blood:37-165`), scratchpad show/hide/slide-out (`ScratchpadData`,
`model.blood:195-356`), focus resolution or tag history. Those are exactly the
state machines with the most interacting booleans, and `verify_model_tests`
covers tags/focus only with hand-written exhaustive loops.
**R4 E3 → 12**, wave W5.

### T6. `assert false` as the failure arm
**320** occurrences, almost all `_ => assert false` in `match` statements (e.g.
`wm/actions_tests.blood:96,130`). No value is printed on failure, so a wrong
variant gives no diagnostic. A helper `assert_unreachable(actual)` that prints
the actual variant would make failures debuggable. **R1 E2 → 4**, wave W5.

### T7. Test file size mirrors the god modules
`runtime/mouse_runtime_tests.blood` 1,748 (94 tests),
`backend/wayland/wayland_tests.blood` 1,576 (77),
`ipc/ipc_server_tests.blood` 1,305 (78),
`runtime/runtime_tests.blood` 1,158 (50). These are as large as their subjects;
they should shrink when the modules split (W6). **R2 E3 → 6**, wave W6.

### T8. Two native test suites for the same Wayland host
`wayland_tests.c` (2,757 C lines, 169 functions) and `backend/wayland/wayland_tests.blood`
(77 Blood tests) both drive the same compositor, with different assertions and
no shared fixtures. One is compiled into production (H3), the other is not.
**R2 E4 → 4**, wave W6.

---

## 6. STRUCTURAL

### S1. `layout/layout.blood` ↔ `runtime/mouse_runtime.blood` cycle
`LayoutTree.resize_edge`/`Node.resize_edge_in` live in
`runtime/mouse_runtime.blood:2472,2540`, while their sibling
`Node.resize_in`/`LayoutTree.resize` live in `layout/layout.blood:614,674`.
`layout.blood` therefore calls into `runtime/` for part of its own tree
algorithm. Moving the two functions into `layout.blood` removes the cycle and
puts all tree resizing in one place.
- **R3 E3 → 9**, wave W6 (both files busy).

### S2. `ui/bar*.blood` ↔ `runtime/mouse_runtime.blood` cycle
`BarHoverState`/`BarHover`/`BarGesture` are defined in `mouse_runtime.blood`
(used by `bar.blood`), while bar hit testing (`hit_test`, `hit_test_with`,
`status_block_at_x`) lives in `bar.blood` and is used by `mouse_runtime`.
`bar_runtime.blood` calls `monitor_by_id`, `bar_position_at_root`,
`bar_local_point` from mouse_runtime; mouse_runtime calls
`bar_snapshot_for_monitor*`, `bar_position_at_root_tray*`, `title_strip_target`,
`bar_title_order_swap` from bar_runtime. The bar model should own `BarHover*`,
and pointer→bar routing should live with the bar.
- **R3 E3 → 9**, wave W6.

### S3. `wm/menus.blood` ↔ `ui/menu_ui.blood` cycle
`Menu` and its state transitions (`open/confirm/cancel/set_filter/move_selection`,
`wm/menus.blood:42-128`) live in `wm`, while `Menu.layout` (geometry) lives in
`ui/menu_ui.blood:133` and is called by menus. Model and view of one type are in
two layers.
- **R2 E2 → 8**, wave W4.

### S4. `main.blood` has too many responsibilities
311 lines: CLI parsing/help (`main_core`), config include resolution and disk
loading (`read_config_text`, `collect_config_includes`, `load_config_at`,
`load_config_from_disk`, `load_effective_config`), three session constructors
(`x11_session`, `wayland_session`, `drm_session`), backend-specific font/input
setup duplicated 3× (`main.blood:212-217`, `:235-239`, `:251-257`), and
`run_session`. Suggested: `cli.blood` (startup.blood already has the pure part),
`config_load.blood`, `session.blood` with one `start_session(backend_kind)`.
- **R2 E3 → 6**, wave W4.

### S5. `ipc_server.blood` is four modules in one file
2,106 lines, 91 functions, spanning:
1. socket lifecycle (`bind/adopt/close/accept/drain/send`, 32-220),
2. config persistence (`persist_*`, 279-530),
3. read-only query projection (`handle_query`, `ipc_*`, 588-1300),
4. mutating commands and window/scratchpad ops (`route_command_at`, 1522-1786).
Plus a 26-line policy block duplicating `floating.blood` (D7).
Split into `ipc_socket.blood`, `ipc_persist.blood`, `ipc_query.blood`,
`ipc_command.blood`. **R3 E4 → 6**, wave W6.

### S6. `Backend` service: 17 methods × 4 implementations, asymmetric intelligence
`runtime/backend.blood:56-80` declares 17 methods implemented by
`X11Backend`, `WaylandBackend`, `WaylandDrmBackend` and `FakeBackendLive`.
`apply` is implemented 3 times (D11), and 3 of its arms are unreachable by
construction (M5). The implementations are very unequal: `backend/x11/x11_backend.blood`
is 1,577 lines with 10 state structs and 40 Cells (it caches borders,
geometries, managed windows, grabs, drag state), while `backend/wayland/wayland_backend.blood`
is thin (state lives in the C host). Same interface, different semantics:
`read_props`, `outputs` and `create_bar` do substantially different amounts of
work per backend, so parity bugs are easy and hard to test.
Options: split the service (`WindowBackend`, `OutputBackend`, `InputBackend`,
`BarBackend`), or document each method's contract with invariants and add a
shared conformance test suite run against all four implementations.
- **R3 E4 → 6**, wave W6.

### S7. 231 extern functions behind 3 flat services
`XcbHost` **75** methods (`backend/x11/x11.blood`), `WlHost` **112**
(`backend/wayland/wayland.blood`), `DbusHost` **44** (`services/dbus.blood`); one more in a test.
This is a flat, ungrouped FFI namespace per backend: no sub-grouping by domain
(window/input/output/selection/tray), so every Blood file that needs one call
pulls the whole service into its `needs` clause. It is also where the dead
externs live (H4-adjacent; e.g. 8 `XcbHost` methods with 0 call sites:
`send_wm_delete`, `send_client_message`, `send_manager_message`,
`send_configure`, `change_property8`, `grab_buttons`, `ungrab_buttons`,
`allow_events`, declared at `backend/x11/x11.blood:371-399`).
- **R2 E4 → 4**, wave W6.

### S8. `ctl` does not duplicate the IPC wire types (good), but adds a third monitor field table
`instantwm/ipc/ctl.blood` reuses `IpcCommand`, `MonitorConfig`, `Response`
from `ipc.blood` directly (no wire-type duplication; `ctl/package.blood`
depends on the instantwm package and `ctl/ctl_main.blood` is 8 lines).
However `ctl.blood:338 MonitorField` + `:351 apply` re-encode the monitor fields
that `MonitorConfig` (`ipc.blood:120`) and `MonitorCfgPatch`
(`config.blood:374`) already describe, making three field tables for one
concept (see D12).
- **R2 E2 → 8**, wave W2.

### S9. `CoreState`/`Runtime` split leaks
See M3/M4. Summary: `CoreState` (15 fields) is meant to be pure WM state, and
`Runtime` (31 fields) impure session state, but `CoreState` carries UI/status
fields and `Runtime` re-groups five exclusive gestures as five Options. The
split itself is sound and worth keeping; the field placement is not.

### S10. `mouse_runtime.blood` is a pure model module placed under `runtime/`
3,133 lines, 162 functions: **41** take `mut rt: Runtime`, **20** take
`CoreState`, **101** are pure (no state service). It contains the hover model
(`HoverOffer`, `HoverState`), bar geometry/hit routing, tag/title drags, tiled
move/resize, slop drawing, insertion previews and scratchpad helpers. Two
thirds of it does not belong in `runtime/`; it should be several modules:
`wm/hover.blood`, `ui/bar_hit.blood`, `wm/drags.blood`, `wm/tree_resize.blood`,
`wm/slop.blood`. This is also the file that produced the current red `blood check`.
- **R3 E3 → 9**, wave W6.

---

## 7. Ranked ledger (all scored findings)

Score = Risk × (6 − Effort). Sorted by score, then risk.

| Score | IDs |
|---:|---|
| 20 | D7, H6 |
| 16 | D3, D6 |
| 15 | M6, H4 |
| 12 | D5, D11, M5, M10, H2, T4, T5 |
| 10 | D4, D14, M1, M2, M9, H1, H9 |
| 9 | H5, T2, T3, S1, S2, S10, L1 |
| 8 | D1, D8, D9, D12, M4, M8, S3, S8, L5, L6, L7, L8 |
| 6 | D2, D10, M3, M7, H3, T7, S4, S5, S6 |
| 5 | D13, M11, H7, H8 |
| 4 | T6, T8, S7 |

L-table entries: L1 `monitor_apply_requests` (R3 E3), L5 `IpcRequest.new`
(R2 E2), L6 `mime_pick` (R2 E2), L7 `ctl_parse` (R2 E2), L8 `socket_path`
(R2 E2), L9 `handle_event` (R3 E3), L10 `run` (R3 E3), plus the C
`wm_poll_event` (R3 E3).

---

## 8. Fix waves

Ordered to avoid the four in-flight agent areas. Each wave is independently
landable and gated. “Free” means no agent is currently editing the file.

### W1. Safe deletions, tautologies and free-module duplicates (free files)
- **Files**: `core/types.blood`, `core/model.blood`, `core/core_state.blood`,
  `core/startup.blood`, `wm/rules.blood`, `wm/tags.blood`, `wm/desktop.blood`,
  `wm/floating.blood`, `ipc/ctl.blood`, `ipc/ipc_server.blood`,
  `backend/common/monitor_policy.blood`, `backend/drm/wayland_drm.blood`, `ui/bar.blood`,
  `runtime/backend.blood` (only the 7 px fallback), `README/STATUS/C-AUDIT/PERF-NOTES`.
- **Items**: M2 (all except Runtime fields), M9, M11 (x11/ctl part), H6, H8,
  H9, D7, D8, D13, D14. Partial H4 (free files only).
- **Fix description**: delete dead fields/functions listed in M2; make
  `visible_content_rect` call `work_rect` (they are provably equal because
  `shows_bar` already excludes real fullscreen); replace `let _ = attach_client`
  with an early return; route `ipc_scratchpad_rect`/`ipc_scratchpad_windows` to
  the `floating.blood`/`model.blood` versions; keep one TOML persist pipeline
  (the removal-aware IPC one) and have `desktop.blood` call it; fix the three
  tautologies; refresh the stale doc claims.
- **Expected gain**: ~20 dead symbols gone, 2 duplicate algorithms removed
  (~60 lines), 1 real correctness hazard closed, 3 dead branches, docs true again.
- **Verification gate**: `blood check` (after the mouse agent lands);
  `blood test --engine vm -k "scratchpad|persist|config"`;
  `xvfb-run -a blood test --release --engine native -k "drm compact"`.

### W2. Config single source of truth + IPC projection
- **Files**: `config/config_toml.blood`, `config/config_runtime.blood`,
  `config/config.blood`, `core/startup.blood`, `ipc/ipc.blood`,
  `ipc/ipc_server.blood`, `ipc/ctl.blood`.
- **Items**: D12, M8, S8, L1 (split `apply_config_entries`).
- **Fix description**: introduce one declarative key registry
  (`(section, field, kind, get, set)`) and drive `apply_config_entries`,
  `config_get_runtime`, `config_apply_runtime`, `config_list` and
  `config_template` from it; split the 537-line function into per-section
  `apply_<section>` functions first (mechanical, no behaviour change), then
  collapse. Align `MonitorConfig.vrr: Option<str>` with `MonitorCfgPatch.vrr`.
  Validate `tap/natural_scroll/left_handed` instead of `value == "true"`.
- **Expected gain**: one place to add a config key instead of 5; the big
  function becomes ~14 functions of 20-60 lines; stringly tri-states become typed.
- **Verification gate**: `blood test --engine vm -k "config"`, `-k "ipc"`,
  `-k "ctl"`; plus `blood check`.

### W3. C host shared helpers + X11 backend caps
- **Files**: `x11_draw.c`, `wayland_bar.c`, `x11_core.c`, `wayland_core.c`,
  new `host_text_util.h/.c` (do **not** touch `wayland_host.h`), `backend/x11/x11_backend.blood`.
- **Items**: D5, D4 (X11 half), M6 (X11 half).
- **Fix description**: move `utf8_next`, `role_for_cp`, `nomatch_*`,
  `cstr_arg`, `host_handle` into one C utility; decide the strict/lenient UTF-8
  policy once and test both rasterizers against the same byte corpus.
  Introduce a shared `BarList` in Blood (parameterize by nothing; it is just a
  list) and have the X11 layer use it first. Replace silent overflow drops in
  `BorderState`/`GrabState` with a documented cap + one-time stderr warning.
- **Expected gain**: 6 C function copies removed; identical text rendering on
  both backends for invalid UTF-8; capacity overflow becomes observable.
- **Verification gate**: `xvfb-run -a blood test --release --engine native -k "x11"`
  and `-k "bar|font"`; compare a captured bar screenshot on both backends.

### W4. Effect/Backend boundary, duplication in free modules
- **Files**: `core/model.blood` (Effect), `backend/x11/x11_backend.blood`,
  `backend/wayland/wayland_backend.blood`, `backend/drm/wayland_drm.blood`, `wm/menus.blood`,
  `ui/menu_ui.blood`, `main.blood`, `core/startup.blood`.
- **Items**: M5, M10, D11, H5, S3, S4, D9 (free-file halves).
- **Fix description**: split `Effect` into `WindowEffect`/`ProcessEffect`;
  delete `SetActiveMode` or implement it; add `Backend.create_overlay(rect)`
  and `Backend.set_colors(theme)`; make `drm_apply_effect` call the same
  `apply_wl_effect(handle, one)` as the nested Wayland backend; move the `Menu`
  model to the same layer as `Menu.layout`; split `main.blood` into
  `config_load.blood` and `session.blood`.
- **Expected gain**: dead effect variant gone (6 sites), backend colour drift
  gone, 13-arm effect switch one copy shorter, main down to ~120 lines.
- **Verification gate**: `blood test --engine vm -k "backend|menu"`;
  `xvfb-run -a blood test --release --engine native -k "backend roundtrip"`;
  nested smoke through `scripts/capture_scenarios.sh` if available.

### W5. Test consolidation, property coverage, flake control
- **Files**: all `*_tests.blood` except `layout/insertion_targets_tests.blood`
  and `runtime/mouse_runtime_tests.blood`; new shared fixture file;
  `bench/events_bench_tests.blood`, `bench/*roundtrip*`.
- **Items**: T2, T3, T4, T5, T6, T7 (non-busy).
- **Fix description**: add one shared fixture module (model/monitor/client
  builders, `select`, `has_rect`, tray item) and delete the 20+ copies; port
  one event-loop test to `FakeBackend` (poll → handle_event → effects) so the
  loop is covered on the VM; add `verify.property` tests for `ClientMode`
  transitions, scratchpad lifecycle and focus resolution; convert bench budgets
  to opt-in (`INSTANTWM_STRICT_PERF=1`); replace `_ => assert false` with a
  diagnostic helper.
- **Expected gain**: fewer duplicated fixtures, VM coverage of the event loop,
  property coverage of the state machines that currently have none, bench suite
  stops flaking under load.
- **Verification gate**: total VM test count ≥ current count and all pass;
  `blood test --release --engine native verify_tests.blood` for properties;
  run the bench suite twice under load to show repeatability.
- **Status (wt/w5)**: T2 done — shared test-only `instantwm/test_fixtures_tests.blood`
  (`_tests.blood` suffix keeps it out of production builds) with model/monitor/
  client/bar/state builders, `fx_select`, `fx_has_rect`, `fx_tray_item`,
  monitor/window snapshot fixtures and `fx_pick`; 39 local fixture definitions
  removed across 15 test files. T4 done — bench `EB_BUDGET_*` and round-trip
  ceilings are opt-in via `INSTANTWM_STRICT_PERF=1` (functional assertions stay
  unconditional; status-source wait bound raised). T5 done — scratchpad
  lifecycle has an exhaustive `verify.Model` (6 phases, Proved + exhausted +
  every phase seen) and a `verify.property`; focus resolution has a
  `verify.property` and the existing exhaustive focus model now asserts
  exhaustion and non-vacuity (visible/selected/sticky/multi-view/shrunk-stack);
  ClientMode already has its exhaustive model in `wm/mode_model_tests.blood`.
  T6 done — `assert_unreachable` / `assert_unexpected` plus variant helpers in
  the shared fixture replaced 210 `assert false` arms in owned test files (0
  remain there). T3 partial — `runtime/backend_tests.blood` now drains
  coalesced events through `MotionCoalescer` + `dispatch_event_now`
  (poll-equivalent → `handle_event` → effects) on native; VM coverage is
  blocked by `Runtime` owning linear host handles whose only consumers
  (`StatusSource.close` → `IoChild.abort`, `IpcServer.close`, `DbusRuntime.close`)
  are statically host effects. Production change needed: a pure loop/tick entry
  point (or a Runtime split between pure loop state and linear host handles)
  so a `FakeBackend` dispatch test can construct and finish a runtime under the
  VM engine.

### W6. Structural splits after the four agents land
- **Files**: `runtime/mouse_runtime.blood`, `runtime/runtime.blood`,
  `layout/insertion_targets.blood` + tests, `layout/layout.blood`,
  `backend/wayland/wayland.blood`, `ui/bar.blood` + `bar_runtime.blood`,
  `ipc/ipc_server.blood`, `wayland_host.h`, `backend/wayland/wayland_tests.blood`.
- **Items**: D1 (remaining sites), D2, D3/T1, D4 (Wayland half), M1, M3, M7,
  S1, S2, S5, S6, S7, S10, H3, T7, T8, L9, L10.
- **Fix description**: move `resize_edge*` into `layout.blood`; split
  `mouse_runtime` into `wm/hover`, `ui/bar_hit`, `wm/drags`, `wm/tree_resize`,
  `wm/slop`; group `Runtime` gesture/hover/menu fields into sub-structs;
  introduce `Model.update_client` and convert the 85 ownership mutations;
  unify `BarList`/`WlBarList`; split `ipc_server` into socket/persist/query/command;
  split `bar.blood` (model / paint / hit test / i3bar parse); split
  `ipc_server`'s and `runtime`'s long functions (L4, L9, L10); decide the fate of
  `wayland_tests.c` (separate test package or an `INSTANTWM_TEST` gate).
- **Expected gain**: no cycles between peer modules; 3 god modules become ~12
  focused ones; the largest function drops from 537 to <80; ownership
  mutations funnel through 2 entry points.
- **Verification gate**: full `blood check`; `blood test --engine vm` (all);
  `xvfb-run -a blood test --release --engine native` (all);
  `blood test --release --engine native verify_tests.blood`;
  plus a before/after `git diff --stat` review of moved code (no behaviour edits
  in the same commit as moves).

### Deliberately not scheduled
- D2's call-site cleanup (143 sites) is low value per unit of conflict risk; do
  it only as part of W6's broad rename, not on its own.
- H1's 371 sites: convert per-file inside whichever wave owns that file; a
  dedicated sweep would conflict with every agent.
- The Rust-original parity gaps are out of scope (docs/architecture/PARITY.md owns them).

---

## 9. Verification protocol and baselines

1. `blood check` must be green before and after every wave. It is **red now**
   for an in-flight edit in `mouse_runtime.blood:1051`, so capture the baseline
   after that agent lands.
2. Fast gate: `blood test --engine vm` (no display).
3. Native gate: `xvfb-run -a -s "-screen 0 1280x800x24" blood test --release --engine native`.
4. Property gate: `blood test --release --engine native verify_tests.blood`.
5. Documented baselines: STATUS.md claims 259 VM / 285 native, but the tree
   has 1,348 test blocks; **record the actual counts** before/after each wave
   instead of trusting the docs.
6. For C host changes, use `BLOOD_CC=clang-19`; debug native linking needs
   `--release` (or lld) per STATUS.md.

---

## Appendix A. Raw measurements used above

```
blood prod lines (non-test)                 34,842
blood test lines (57 files)                 20,144
C host lines (hand-written)                 21,413
C all (.c/.h incl generated protocols)       56,019
.blood files outside store                    111
test blocks                                1,348
prop blocks                                    0
verify.property calls                          6
let _ = (prod, non-vendored)                   371
catch blocks (prod)                           155
catch { _ => } (prod)                           42
?? fallbacks (prod)                            243
TODO/FIXME/HACK (Blood / C-H)               13 / 20
replace_at call sites                    123 (95 prod)
tag_raw(tag_single(..))                       143
tag_single(1)                                 200
XcbHost / WlHost / DbusHost externs      75 / 112 / 44
wmwl_test_* externs (Blood)                    48
wayland_tests.c lines/functions         2,757 / 169
Backend service methods                        17
EffectiveConfig pub fields                    116
Runtime / CoreState / Monitor / Client fields 31 / 15 / 27 / 30
WindowProps fields                             17
mouse_runtime functions        41 runtime / 20 CoreState / 101 pure
std.cell.Cell uses (prod)                       55
monitor.blood duplicate Rect helpers             2
```

## Appendix B. Dead-symbol shortlist (delete candidates)

`NO_WINDOW` (`model.blood:19`), `ActiveMode.is_transient`
(`core_state.blood:23`), `ClientMode.tiled` (`model.blood:52`),
`Model.record_client_geometry` (`:1034`), `Model.scratchpad_windows` (`:829`),
`percent_or` (`types.blood:20`), `Rect.total_width/total_height`
(`types.blood:44-45`), `toggle_view_tag_idx`, `tag_cell_drawn`,
`pending_prune_launches`, `drm_apply_lid_policy` (`backend/drm/wayland_drm.blood:852`),
`config_value_is_valid_number`, `CoreState.num_tags`, `CoreState.selected_mon_id`,
`CoreState.pending_scratchpad_hide_windows`,
`services/dbus.blood get_property/get_all_properties/dbus_on_method`,
`services/sni.blood fetch_item/watcher_registered_items/sni_register_host`,
8 dead `XcbHost` externs (`backend/x11/x11.blood:371-399`),
and the dead C functions behind them (`wm_grab_buttons`, `wm_ungrab_buttons`,
`wm_allow_events`).

Fields: `Runtime.exiting`, `CoreState.last_client`, `CoreState.pending_hides`,
`CoreState.overview_saved_view`, `Monitor.bottom_indicator_win`.

## Appendix C. `blood lint` baseline (Blood 0.0.21/0.0.22)

`blood lint` is new in 0.0.21. Baseline on this tree at the 0.0.22 upgrade
(project files only; W4/W5 and systray work already landed):

```
1375 needless_clone       (advice; many are in Copy-struct hot paths)
 173 unwired_export       (public + tested, no production caller)
 132 clone_in_loop
  74 empty_catch_swallow
  30 silent_catch
  19 large_copy_struct
  13 shadowed_param
  13 bool_param_flag
   9 conditional_assert
   5 swappable_str_params
   5 sleep_in_test
   3 redundant_self_copy
   2 unused_local
   2 remove_front_in_loop
   2 assertless_test
   1 unsafe_text_push_byte
   1 map_double_probe
```

`unwired_export` is a direct port-completeness worklist: functions that are
implemented and tested but never reached from production code (e.g.
`AnimationQueue.displayed_rect`, `Client.restored_border_width`,
`Client.scratchpad_restore_focus`, `CoreState.take_finished_scratchpad_hides`,
`DrmSessionState.begin_flip`, `DbusRuntime.for_connections`). Each should be
either wired into its real call site or deleted with its tests. The
`empty_catch_swallow`/`silent_catch` clusters and `clone_in_loop` are the
next lint-driven cleanup waves.

## 10. W6 status (structural splits, branch `wt/w6` off `60808bb`)

Landed (behaviour kept identical; all production functions moved verbatim unless
noted):

- **S10 / mouse_runtime**: `runtime/mouse_runtime.blood` (4,164 lines) split into
  `wm/hover.blood`, `wm/drags.blood`, `wm/title_drag.blood`,
  `wm/tag_drag.blood`, `wm/tree_resize.blood`, `wm/slop.blood`,
  `wm/overlay.blood`, `wm/model_helpers.blood` and `ui/bar_hit.blood`;
  `runtime/mouse_runtime.blood` is now a short index stub.
- **S1**: `Node.resize_edge_in`, `LayoutTree.resize_edge` (plus
  `clamp_weight_min`/`f64_abs`) moved into `layout/layout.blood`.
- **S2**: `BarHoverState` moved to `ui/bar.blood`; `bar_local_point` moved to
  `ui/bar_runtime.blood`; `monitor_by_id` lives in `wm/model_helpers.blood`.
  `bar_runtime` no longer calls pointer-policy modules.
- **Runtime split / L9 / L10 / M3 partial / M2**: `runtime/runtime.blood`
  (2,659 lines) split into `events`, `input`, `client_messages`, `tray`,
  `menu_runtime`, `monitors`, `loop` and `animation`; `handle_event` arms and
  `run` ticks are per-step helpers. `hover_win`, `bar_hover`, `title_drag`,
  `slop`, `last_mods` grouped into `PointerState`; dead `Runtime.exiting`
  deleted. Remaining Runtime gesture/menu fields stayed direct because
  non-owned tests (`focus_runtime_tests`, `x11_backend_tests`,
  `xwayland_tests`, `hover_model_tests`, `menu_process_tests`) access them.
- **S5 / L4**: `ipc/ipc_server.blood` (2,170 lines) split into
  `ipc_socket`, `ipc_persist`, `ipc_query`, `ipc_command`; `route_command_full`
  split per command family plus reload/wallpaper/theme/test helpers.
- **Bar split**: `ui/bar.blood` became the pure model, with `bar_i3bar`,
  `bar_status`, `bar_paint` extracted and `hit_test` living with
  `ui/bar_hit.blood`; `bar_runtime` remains the CoreState bridge.
- **D4 (Wayland half)**: `WlBarList` is now a thin wrapper in
  `backend/wayland/wayland_bar_list.blood` over the shared `BarList`; `BarList.remove`
  added in `backend/wayland/bar_list_ext.blood`; Wayland backend/DRM callers unchanged.
  `fuzz/parser_fuzz_tests.blood` was updated (3 lines) to fill through
  `WlBarList.push` instead of touching the old fields directly.
- **D1 / M1**: `Model.update_client`, `update_client_at`, `update_monitor`,
  `update_monitor_at` live in `wm/model_helpers.blood`; all owned production
  ownership mutations converted (remaining ones are in non-owned `wm/*`/tests).
  `Model.invariant_violations` added plus focused tests for helpers, invariants
  and `WlBarList` removal.

Deferred / skipped (ownership or low-value churn):

- **D2**: needs `TagMask`/`core/types.blood` (not owned); `tag_raw` is still
  required at `u32` boundaries.
- **D3 / T1**: the 16 exact-copy `ref_*` helpers were already gone at base;
  the remaining `ref_insertion_targets` pipeline is an intentional independent
  differential oracle and was kept.
- **S6 / S7 / M7 / H3 / T8**: require edits in non-owned `runtime/backend.blood`,
  `backend/x11*.blood`, `backend/wayland/wayland_backend.blood`, `wayland_host.h`,
  `wayland_tests.c`, `package.blood` or `backend/drm/wayland_drm.blood`.
- **M4**: `core/core_state.blood` is not owned. **M1** runtime hookup of
  `invariant_violations` is limited to tests (no production debug toggle).
- **T7**: `*_tests.blood` files were not moved/split (pure churn, same tests);
  only focused tests for new seams were added. **ui/bar_runtime** and
  **insertion_targets** large functions were left intact; both are cohesive
  pure/bridge modules after the cycle moves.

Verification (shared store, `TMPDIR` set; transient multi-agent store races
were retried until clean):

- `blood check`: `ok: check`
- VM baseline before W6: `picked=1241 executed=845 passed=845 failed=0
  skipped=0 refused=396`; final W6: `picked=1247 executed=851 passed=851
  failed=0 skipped=0 refused=396`.
- Native final (`xvfb-run ... --release --engine native`):
  `picked=1247 executed=1235 passed=1235 failed=0 skipped=0 refused=12`.
- Native `layout/verify_tests.blood`: `picked=4 executed=4 passed=4`.
- Release build: `ok: built instantwm.main -> instantwm`.
