# instantWM in Blood

A rewrite of [instantWM](../instantWM) (a hybrid tiling/floating window manager
for X11 and Wayland) in [Blood](https://blood-lang.org/), a memory-safe systems
language with typed effects.

## Screenshots

Captured on Xvfb (1600×900) with the X11 backend:

![tiling](https://raw.githubusercontent.com/paperbenni-bot/instantWM-blood-assets/main/tiling.png)
*Tiled clients with the bar.*

![floating](https://raw.githubusercontent.com/paperbenni-bot/instantWM-blood-assets/main/floating.png)
*Floating dialog over tiled windows.*

![tags](https://raw.githubusercontent.com/paperbenni-bot/instantWM-blood-assets/main/tags.png)
*Second tag occupied while the first stays in the bar.*

![overview](https://raw.githubusercontent.com/paperbenni-bot/instantWM-blood-assets/main/overview.png)
*Overview mode.*

## Layout

```
instantWM-blood/
├── README.md, STATUS.md, AGENTS.md
├── docs/                  # living docs, audits, notes, history (see docs/README.md)
│   ├── README.md          # docs index
│   ├── TESTING.md, BACKLOG.md, BACKEND-CONFORMANCE.md
│   ├── architecture/      # PARITY.md, PROTOCOLS.md
│   └── archive/           # dated audits, notes and history (not current)
├── instantwm/             # the WM package (entry: instantwm.main)
│   ├── package.blood      # manifest (deps: toml/image/svg; test: verify + testclients)
│   ├── main.blood, session.blood, config_load.blood, logging.blood
│   ├── core/              # types, model, core_state, keyboard, startup
│   ├── layout/            # split tree, presets, insertion targets, arrange
│   ├── wm/                # actions, focus, tags, rules, manage, floating,
│   │                      # overview, menus, desktop
│   ├── config/            # typed config, themes, TOML decode, runtime keys
│   ├── runtime/           # event loop, Backend/TextMetrics services, input/config apply
│   ├── services/          # D-Bus, SNI tray, GlobalShortcuts portal, wallpaper helper
│   ├── ui/                # bar scene/runtime, paint list, status, tray menu
│   ├── ipc/               # JSON IPC protocol, server, instantwmctl client
│   ├── systray/           # icon theme lookup
│   ├── backend/
│   │   ├── common/        # shared FFI/window ABI, monitor policy, selection, dbus host
│   │   ├── x11/           # X11 backend + hosts, XWayland, XEmbed tray
│   │   ├── wayland/       # Wayland compositor/protocol hosts, nested host window
│   │   └── drm/           # DRM/KMS direct backend + lease/route policy
│   ├── protocols/         # vendored/generated Wayland protocol .xml/.c/.h bindings
│   ├── generated/         # generated ABI/state/event C and Blood files
│   ├── x11_host.h, wayland_host.h  # shared C ABI contracts
│   ├── bench/, fuzz/      # benchmarks and stress tests
│   └── *_tests.blood      # tests (shared fixtures: test_fixtures_tests.blood)
├── testclients/           # test-only native C clients + adv_x11.c (test_deps of instantwm)
├── ctl/                   # standalone instantwmctl package
└── scripts/               # checks, generators, test runner, harnesses, benchmarks
```

See [`AGENTS.md`](AGENTS.md) for layout and invariants, and
[`docs/README.md`](docs/README.md) for the documentation index.

## Building

Build with Blood 0.0.30 and Clang 16+ on x86_64 or 18+ on ARM64 (19 recommended). After a toolchain upgrade, run `blood pkg update` at the workspace root to refresh the shared lockfile. Run the following commands in `instantwm/`.

```sh
blood check
blood lint                        # soundness/style/dead-code lints (0.0.21+)
blood test --engine vm --timeout 180  # no display needed
BLOOD_JOBS=1 xvfb-run -a -s "-screen 0 1280x800x24" \
  blood test --release --engine native  # serialize tests sharing one Xvfb display
blood run --release               # start on X11 (uses $DISPLAY)
blood run --release --backend nested  # inside another Wayland compositor
```

## Contributing

For a local edit, start with `blood check` and the tests for the changed
file; `just check` also runs the static drift/conformance/generator checks
(`python3 scripts/check_static.py`). From the repository root, `scripts/test.sh vm services/portal_prompt.blood`
checks shortcut prompt logic. Use `scripts/test.sh native -k 'clipboard roundtrip'`
for a real Wayland client on a private display. The wrapper runs Blood
inside Bubblewrap and keeps desktop effects out of the active session.

See [Testing](docs/TESTING.md) for engine selection and broader checks,
[AGENTS](AGENTS.md) for layout/invariants, [Docs index](docs/README.md) for the rest,
and [Worktrees](scripts/README.md#parallel-agent-worktrees) for shared builds.

## Installing

`just install` (or `./scripts/install.sh`) builds release binaries for both
`instantwm/` and `ctl/`, then installs them with `install -m 755`:

```sh
just install              # release build (default)
just install-debug        # debug build
```

It installs:

- `instantwm`, `instantwmctl`, `instantwm-session`, `startinstantos`,
  `startinstantwm`, `instantwm-debug` into `${PREFIX:-/usr/local}/bin`
- X11 and Wayland session entries under `/usr/share/xsessions` and
  `/usr/share/wayland-sessions`
- portal routing (`instantwm-portals.conf`, `instantwm.portal`) and
  `instantwm-session.target`

`sudo` (or `doas`) is used per install command; `PREFIX` and `DESTDIR` are
supported for packaging. Because `install` replaces the file rather than
truncating it in place, `just install` works while instantWM is running: the
old binary stays mapped until the current session exits, and the new one is
used on the next start.

## What Blood buys over the Rust original

- **Effects instead of trait-object contexts**: the backend is a `Backend`
  service, so tests `provide { FakeBackend }` and the core never touches X11.
- **Refinement types** (`TagNumber`, `Percent`) make invalid tags and
  percentages unrepresentable at API boundaries.
- **In-place `mut` mutation** replaces the Rust split-borrow gymnastics
  (`WmCtx`/`ClientView` dance).
- **JSON on the wire** (`@derive(std.Json)`) instead of bincode plus a JSON
  fallback.
- **Property tests** (`pkg/verify`) over layout invariants and a pure state
  machine; they already shrank a real generator bug to a minimal case.

See `STATUS.md` for the current feature matrix.

## Benchmarks

Build/test timing harnesses live in `scripts/bench-builds.sh` and
`scripts/bench-iteration.sh`; runtime benchmarks live in
`scripts/bench-runtime.sh` and [`instantwm/bench/README.md`](instantwm/bench/README.md).
Dated measurements from earlier revisions are archived in
[`docs/archive/notes/ITERATION.md`](docs/archive/notes/ITERATION.md) and
[`docs/archive/notes/RUNTIME-PERF-2026-12-23.md`](docs/archive/notes/RUNTIME-PERF-2026-12-23.md).
Rerun the harness on current HEAD for current numbers.
