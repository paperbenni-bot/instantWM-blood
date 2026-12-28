# Developer-experience audit — 2026-12-28

Scope: current `master` (Blood 0.0.25), after the FFI host port and the recent
performance/correctness commits. This pass focused on maintainability,
duplicated/drifted logic, long-file ownership, and turning past bug classes
into checks and proofs. Historical snapshots live in `TECH-DEBT.md` and
`docs/READABILITY-AUDIT.md`; this file tracks the current pass.

## Correctness / drift bugs found and fixed

- **Initial scratchpad promotion never ran** (`wm/manage.blood`,
  `wm/floating.blood`). `manage_client` called `promote_to_scratchpad` before
  inserting the client into the model, so the lookup failed, `promoted` still
  became true, rules were skipped, and identity/rule scratchpads were adopted
  as ordinary windows. Promotion now has a pure `promote_client_to_scratchpad`
  helper used by `manage_client` and the model wrapper; rule effects are
  applied and focus-restore targets are remembered. Tests cover identity,
  rule, borderless+geometry, and taken-name cases (`wm/rules_tests.blood`).
- **Workspace projection had two sources** (ext-workspace). `wayland_sync_ewmh`
  also pushed EWMH desktop names/count/single active desktop into
  ext-workspace, overwriting the selected-monitor tag snapshot on refresh and
  at startup. EWMH and workspace snapshots are now separate;
  `sync_backend_protocols` publishes workspaces explicitly. Added
  `wayland workspace projection ignores the EWMH desktop namespace`
  (`backend/protocol_tests.blood`). EWMH publication also only advances its
  hash after a successful `xwl_sync_ewmh`, so pre-ready/restarted XWayland is
  retried, and `xwh_stop_impl` clears stale XWayland EWMH fields.
- **XDG role reopen inherited stale state** (same class as the previous
  layer-shell reopen fix). New/cleared xdg surfaces now reset toplevel/popup
  fields, popup geometry and grab state (`xdh_role_state_reset`). The native
  xdg-shell test recreates a toplevel on the same surface and verifies clean
  size hints/geometry.
- **Commit model drifted from the live surface host** after fixed-size
  toplevel support. `wayland_commit.blood` now calls the shared
  `toplevel_initial_size` (geometry then min hints then 1x1) and has a matching
  model test in `backend/wayland_lifecycle_tests.blood`.
- **X11 bar event mask drift**: the host creation mask omitted
  `PointerMotion` while the backend later re-selected it. Both now agree by
  construction, pinned by `x11_window_host_tests.blood`.
- **Insertion previews used different minimums than arrange**: previews used
  raw border width / always-on hints / non-smart gaps. Added shared
  `arrange_minimums` (`layout/arrange.blood`) and switched drag/placement
  previews to it; test covers CSD, smart gaps and `resize_hints` off.
- **Focus stacking optimization duplicated layer rules** and could miss a
  projected change when new layers/promotions are added. Shared
  `layer_promotes_tiled_focus` and a parity test compares the predicate
  against actual `z_order_projection` changes over state matrices.
- **Non-client button presses skipped workspace/EWMH refresh** when they
  changed tags with no effects; `runtime/events.blood` now treats bar/root
  clicks as non-quiet while still keeping client click noise cheap.
- **Border dedupe duplicated the focus/floating predicate**: `manage.blood`
  now calls `Model.client_border_state` and the stale layout comment is fixed.

## Static checks and proofs introduced

- `python3 scripts/check_static.py` (also `just check`) now runs boundary/model
  inventory checks, backend conformance, all generators' `--check` modes
  (host fields, state slots, Wayland events, keysym lookup), Wayland
  protocol-wire checks including **Blood** global version validation, and X11
  `WmHost` offset checks, plus shell/python syntax checks.
- `scripts/check_wayland_protocols.py` now parses Blood `global_create`
  registrations rather than only obsolete C calls; it validates 53 literal
  global versions and reports dynamic helper-driven versions.
- `scripts/generate_keysym_lookup.py` derives the bucketed lookup from the
  single keysym table (no more two hand-edited 2,232-entry copies).
- `scripts/check_x11_offsets.py` pins raw `WMHOST_*_OFFSET` constants to
  `_Static_assert(offsetof(WmHost, ...))` in `x11_host.h`.
- `check_test_boundaries.py` now rejects empty test bodies, handles
  triple-quoted fixtures, and skips declaration-like text inside literals;
  `test_boundaries_test.py` covers both.
- `backend/host_abi_tests.blood` is no longer an empty placeholder; it checks
  scalar boxes, fixed-point/argument conversions and unique in-range
  `BLOOD_SLOT_*` tables. `wayland_ffi.blood` bounds slot reads/writes.
- Runtime config change detectors (`monitor_config_hash`, `input_config_hash`,
  cursor/font hashes) now have field-mutation tests, not only text-fingerprint
  tests.
- Extended `Model.invariant_violations` to check cross-monitor duplicates,
  duplicate stack/z-order entries and omitted clients; tests cover them.
- `scripts/agent_worktree.sh rm` keeps unmerged branches unless `--force`.

## Duplication / structure cleanup

- Added `backend/ffi_util.blood` with shared intrusive `wl_list`, C-string
  bytes and decimal helpers; host modules now delegate to one implementation
  instead of 10+ slightly different copies (including inconsistent null
  guards).
- Deduplicated DRM tablet proximity/axis translation and render-host buffer
  release body.
- Removed the dead/broken `scripts/check_drm_transfer.sh` +
  `scripts/drm_transfer_test.c` (they included deleted `wayland_drm.c`);
  `drm_routes_tests.blood`/`wayland_drm_tests.blood` cover the synthetic
  routing/card/copy behavior and the docs no longer claim the dead script.
- Fixed misleading stale-C references in production comments (marked
  historical), `docs/CODEMAP.md`, `PARITY.md`, bench/docs layout and
  toolchain/test counts.

## Tooling fixes

- `capture_scenarios.sh` forces `--backend x11`, isolates HOME/config/runtime
  and autostart, and propagates scenario setup failures instead of exiting 0.
- `capture_cursor_shapes.sh` discovers the inner socket dynamically, uses a
  proper temp default, and uses its own name in messages.
- `analyze_screenshots.py --only` fails when it matches zero scenarios; parser
  duplicate removed.
- `bench-builds.sh` edits a real file with content (not a nonexistent file via
  `touch`); `bench-iteration.sh` parses multiline `c_sources`, edits real C
  test sources and honors `BLOOD_CC`; `bench-runtime.sh` drops a deleted
  overlay path.
- `scripts/README.md` is now a tool index; `AGENTS.md` and the tests README
  point at the static check entry point.

## Remaining structural follow-ups (not attempted in this pass)

- Very large port-era host files (`drm_host_impl.blood`, `hostwin_host.blood`,
  `tablet_host.blood`, `xwayland_host.blood`, `surface_host.blood`) still mix
  several ownership areas and contain many test-only `@c_fn` hooks linked into
  production. Splitting them and gating test hooks needs a dedicated ABI move.
- Several host modules still keep manual read/write mirrors of C records
  (`surface_host.blood` pending/cache state, `tablet_host.blood` table
  init/free lists) that would benefit from generated field helpers.
- `scripts/bench-runtime.sh`/perf hash pairs and ABI field-offset mirrors are
  covered by tests/checks now, but further consolidation is possible.
- Native test clients and `*_tests.c` remain compiled into the package C
  sources; a separate test target/package would reduce release surface.
