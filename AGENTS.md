# Contributor & agent guide (instantWM Blood port)

Read this first, then [`docs/CODEMAP.md`](docs/CODEMAP.md) for the file-by-file map,
data flow, host boundaries and "how to change X" recipes. This repo is a Blood
port of instantWM (X11 + nested Wayland + DRM/KMS tiling window manager); the
package lives in `instantwm/`, the standalone `instantwmctl` client in `ctl/`,
and the C host shims sit next to the Blood files in `instantwm/*.c|*.h`.

## Ground rules

- **Blood conventions:** no `let mut`; no imports; write `mut`/`move` at call
  sites. Run `blood guide`, `blood guide std`, `blood guide list` if unsure.
- **Keep behavior identical unless the task says otherwise.** Tests are the
  contract; add a focused test when changing behavior.
- **Stable external identifiers — do not rename:** IPC JSON field/command names,
  config TOML keys, CLI flags/action names, X11 atom names, Wayland protocol
  interfaces, generated protocol files, serialized enum strings, and C ABI /
  `@c_symbol` names (`wm_*`, `wmwl_*`, `wmdbus_*`, `host_*`, `wm_test_*`).
  `@repr(C)` structs in Blood must match their C peers in `x11_host.h` /
  `wayland_host.h` field for field.
- **No duplicated sources of truth:** backend-neutral logic lives in Blood
  (`core/`, `layout/`, `wm/`, `ui/`); C hosts own X11/Wayland/libdbus handles and
  wire state. When a pure Blood model mirrors a C state machine, the native
  tests cross-check both (see `wayland_scene.blood`, `wayland_commit.blood`,
  `backend/selection.blood`).
- **Worktree/build hygiene:** shared Blood store is passed explicitly:
  `BLOOD_CC=clang-19 blood <verb> --db /home/benjamin/stuff/instantWM-blood/.blood`.
  Never symlink `.blood`. If `/tmp` is small, set `TMPDIR` to a scratch dir
  (e.g. `/home/benjamin/stuff/.tmp`). The shared store records the checkout
  root in `.blood/k2-cache/checkout-root.main`; when worktrees share one store,
  point that marker at your worktree before running Blood (and expect transient
  races if other agents run concurrently):
  `printf '%s' "$PWD" > /home/benjamin/stuff/instantWM-blood/.blood/k2-cache/checkout-root.main`
  (run from your worktree root). Worktree helper:
  `scripts/agent_worktree.sh new NAME [BASE]` / `rm NAME --force` / `list`.

## Commands

Run from `instantwm/` unless noted (see `scripts/README.md` for the worktree flow):

```sh
scripts/check_backend_conformance.py
BLOOD_CC=clang-19 blood check --db /home/benjamin/stuff/instantWM-blood/.blood
BLOOD_CC=clang-19 blood lint  --db /home/benjamin/stuff/instantWM-blood/.blood
BLOOD_CC=clang-19 BLOOD_JOBS=1 blood test --engine vm --db /home/benjamin/stuff/instantWM-blood/.blood
xvfb-run -a -s "-screen 0 1280x800x24" \
  env BLOOD_CC=clang-19 BLOOD_JOBS=1 blood test --release --engine native --db /home/benjamin/stuff/instantWM-blood/.blood
BLOOD_CC=clang-19 blood build --release --db /home/benjamin/stuff/instantWM-blood/.blood
```

- **VM suite** (`--engine vm`): fast pure logic + property/verify models;
  refuses host-effect tests. Current full VM: picked=1585, executed=1027,
  refused=558, 0 failures (exit status 2 is the refusal status).
- **Native suite** (`--release --engine native`, under `xvfb-run`): real X11
  host, Wayland headless/nested host, D-Bus, process tests; current full run:
  picked=1585, executed=1573, refused=12, 0 failures (exit status 2 expected).
  Blood 0.0.23 runs test cohorts in parallel by default; `BLOOD_JOBS=1`
  serializes them because the X11 tests share the `xvfb-run` display (on
  0.0.22 the default was already serial).
- Run a single test file/target with `blood test ... <file>` or `-k <name>`;
  see `instantwm/bench/README.md` for benchmarks (`blood bench ...`).
- Release build: `cd instantwm && BLOOD_CC=clang-19 blood build --release --db ...`.

## Where to look first

| Need | File |
|---|---|
| Module/file map, data flow, services, recipes | [`docs/CODEMAP.md`](docs/CODEMAP.md) |
| Feature status / gaps | [`STATUS.md`](STATUS.md), [`docs/BACKLOG.md`](docs/BACKLOG.md) |
| Known debt / audit history | [`TECH-DEBT.md`](TECH-DEBT.md), [`C-AUDIT.md`](C-AUDIT.md), [`PARITY.md`](PARITY.md), [`PROTOCOLS.md`](PROTOCOLS.md) |
| Worktree + screenshot harness | [`scripts/README.md`](scripts/README.md) |
| Benchmarks | [`instantwm/bench/README.md`](instantwm/bench/README.md) |
| Readability audit of this tree | [`docs/READABILITY-AUDIT.md`](docs/READABILITY-AUDIT.md) |

## Quick orientation

- **State**: `core/model.blood` (Client/Monitor/Model, `Effect`),
  `core/core_state.blood` (modes, focus memory, pending hides),
  `core/types.blood` (Rect/Point/Size, TagMask, mods, keysyms, Rgba).
- **Pure WM logic**: `layout/` (tree, presets, insertion targets, arrange),
  `wm/` (actions, focus, tags, rules, manage, floating, overview, menus,
  desktop).
- **Loop & boundary**: `runtime/backend.blood` declares the `Backend` and
  `TextMetrics` effect services and `BackendEvent`; `runtime/runtime.blood`
  drains events, calls `handle_event` -> `Vec<Effect>` -> `apply_effects` ->
  `Backend.apply`; `runtime/mouse_runtime.blood` holds hover/drag/tag policy.
- **Backends**: `backend/x11_backend.blood` + `backend/x11.blood` +
  `x11_*.c`; `backend/wayland_backend.blood` + `backend/wayland.blood` +
  `wayland_*.c`; `wayland_drm.blood` + `wayland_drm.c`.
- **UI/IPC**: `ui/bar.blood` + `ui/bar_runtime.blood` + `ui/paint.blood`;
  `ipc/ipc.blood` (wire types) + `ipc/ipc_server.blood` + `ipc/ctl.blood`.
- **Tests**: `*_tests.blood` beside the module; shared fixtures in
  `instantwm/test_fixtures_tests.blood` (auto-included in the test batch because
  of the `_tests` suffix); model/property tests use `pkg/verify`; native tests
  drive the real C hosts.

## Naming style (new code)

Use full words for helpers, fields and locals (`monitor`, `window`, `geometry`,
`effects`, `configuration`); reserve short names for conventional loop indices
in small geometry math and for established wire/protocol vocabulary (`X11`,
`xcb`, `EWMH`, `Wayland`/`wl_`, `Wmwl` host wire records, `DRM`, `D-Bus`, `SNI`,
`XEmbed`, `i3bar`). Test fixtures use a domain prefix such as
`runtime_fixture_*`, `mouse_fixture_*`, `bar_runtime_fixture_*`; do not add new
`fx_*`/`rtt_*`-style prefixes. Every non-trivial module starts with a short
"what this owns / what it talks to" comment, and any magic bitmask/flag gets a
named constant or an inline explanation.

## Submitting changes

- Keep diffs focused; don't mix mechanical renames with behavior changes.
- Run `scripts/check_backend_conformance.py`, `blood check`, VM tests, native
  tests (under Xvfb), `scripts/check_nested_session.sh` and the release build.
  Classify any new default-bodied `Backend` method in
  `docs/BACKEND-CONFORMANCE.md`.
- Commit on your worktree branch; do not push/merge unless asked.
