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
│   ├── CODEMAP.md         # file map, data flow, host boundaries, recipes
│   ├── TESTING.md, BACKLOG.md, BACKEND-CONFORMANCE.md
│   ├── architecture/      # docs/architecture/PARITY.md, docs/architecture/PROTOCOLS.md
│   ├── audits/            # DX/readability/C/parity audits, adversarial + QA reports
│   ├── notes/             # TECH-DEBT, perf notes, client investigations
│   └── history/           # dated snapshots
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

See [`docs/CODEMAP.md`](docs/CODEMAP.md) for the per-file map, event/effect
flow, C host boundaries and "how to change X" recipes.

## Building

Build with Blood 0.0.25 and Clang 16+ (19 recommended). After a toolchain upgrade, run `blood pkg update` at the workspace root to refresh the shared lockfile. Run the following commands in `instantwm/`.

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
[Code map](docs/CODEMAP.md) for compatibility and implementation notes,
and [Worktrees](scripts/README.md#parallel-agent-worktrees) for shared builds.

## Installing

`just install` (or `./scripts/install.sh`) builds release binaries for both
`instantwm/` and `ctl/`, then installs them with `install -m 755`:

```sh
just install              # release build (default)
just install-debug        # debug build
```

It installs:

- `instantwm`, `instantwmctl`, `startinstantos`, `instantwm-debug` into
  `${PREFIX:-/usr/local}/bin`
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

## Compilation and test benchmark

Wall-clock build and test times of the Blood port against the Rust original,
re-measured on **2026-12-25**. Blood was benchmarked from a clean snapshot of
commit `d717177` (`git archive HEAD`, never the working tree) with Blood
0.0.22; the Rust compilation numbers are the unchanged 2026-12-23 run of
`dc30735` (`dev`) and were not re-run. Every Blood scenario ran in a freshly
extracted copy and was timed with `/usr/bin/time`; `uptime` was recorded
around each run (load average 3.3-7.0 during this run — less loaded than the
previous 11-27 run, so cold-build numbers improved partly due to lower system
contention; treat differences under ~20 % as noise). Reproduce the build timings with
[`scripts/bench-builds.sh`](scripts/bench-builds.sh) (`RUST_BENCH=0` skips the
Rust side and keeps the recorded numbers), and the test timings with
[`scripts/bench-iteration.sh`](scripts/bench-iteration.sh).

### Machine and toolchains

| | |
|---|---|
| CPU | AMD EPYC-Rome, 32 vCPUs (KVM), 1 thread/core |
| Memory | 62 GiB |
| OS | Ubuntu 24.04.5 LTS, Linux 6.8.0-155 |
| Blood (2026-12-24) | 0.0.22 (`#22a8a91f`, store vintage `#97d9c993`), `BLOOD_CC=clang-19` |
| Blood (2026-12-23 baseline) | 0.0.19 (`#5e13f0cd`, store vintage `#c0ae8ad1`) |
| C compiler | clang 19.1.1 |
| Rust (unchanged run) | cargo/rustc 1.100.1 |

### Build times: Rust vs Blood

Best of two runs (matching the earlier methodology); in the last column > 1
means Rust is slower. Blood at `d717177` vs Rust at `dc30735`.

| Scenario | Blood | Rust | Rust / Blood |
|---|---:|---:|---:|
| Cold build, debug (`blood build` / `cargo build`) | 13.5 s | 80.8 s | 6.0x |
| Cold build, release | 14.6 s | 318.3 s (5:18) | 22x |
| Warm build, one file touched | 2.5 s | 8.6 s | 3.5x |
| Warm build, one file touched, release | 2.9 s | 276.3 s (4:36) | 94x |
| No-op rebuild | 2.5 s | 0.2 s | 0.08x |
| No-op rebuild, release | 2.5 s | 0.2 s | 0.08x |

The last two rows remain the one place Rust wins: `blood build` re-links even
when nothing changed, so its incremental floor is ~2.5 s (up from ~2.2-2.4 s
at `bf6adb3`); cargo's is ~0.2 s. On an actual edit Blood is still 3.5x faster
in debug and ~94x faster in release.

Raw Blood runs (best-of-two table above): release cold 19.10/14.59 s, release
warm 2.94/2.97 s, release no-op 2.52/2.47 s, debug cold 13.78/13.54 s, debug
warm 2.46/2.51 s, debug no-op 2.50/2.57 s. (The first cold release run warms
the global package cache; the second matches the old protocol.) The Rust raw
runs are unchanged: debug cold 80.8 s (clean re-run; 44.3 s via the mise
`mbx` cache), release cold 318.3 s clean / 311.9 s `mbx`, release warm 276.3 s
clean / 301.0 s `mbx`, no-op 0.2 s.

### Test times (Blood)

Clean snapshot of `d717177`, warmed store, two runs (median identical to
~0.1 s). Load average 3.3-7.0 during the test runs.

| Command | Median | Counts (picked / passed / refused) | Previous (bf6adb3, 1124 tests) |
|---|---:|---|---:|
| `blood check` (no-op) | 0.03 s | - | 0.03 s |
| `blood build --release` (no-op) | 2.46 s | - | 2.6 s |
| `blood test --engine vm` | 183.7 s | 1489 / 975 / 514 | 128.6 s (779 passed) |
| `blood test --release --engine native` (Xvfb) | 91.2 s | 1489 / 1477 / 12 | 51.8 s (1112 passed) |
| native, single target `backend/x11/x11_backend.blood` | 63.8 s | 120 / 118 / 2 | 17.7 s (81 passed) |

The suite grew from 1124 picked tests (779 executed on VM, 1112 on native) to
1489 picked (975 executed on VM, 1477 on native): VM wall time grew 1.43x
(165 -> 188 ms per executed test) and native 1.76x (46.6 -> 61.8 ms per
executed test), reflecting the larger test count, C host test harnesses and
new protocol/portal/adversarial suites. The native suite still exits with
status 2 because 12 tape/fuzz tests are refused on the native engine; 0 tests
fail.

### Lines of code

| | Lines | What |
|---|---:|---|
| Blood | 108,133 | `*.blood` in `instantwm/` at `d717177`, tests included (was 73,839 at `bf6adb3`, 4.04x `5fc9a04`) |
| Blood (hand-written C hosts, test harnesses + headers) | 51,472 | `*.c` + `*.h` recorded at the benchmark snapshot, excluding generated protocol bindings |
| Blood (generated protocol code) | 49,780 | `*-protocol.c` / `*-protocol.h` from wayland-scanner |
| Rust | 139,606 | `src/**/*.rs` at `dc30735`, inline tests included |
| Rust (tests/) | 1,462 | separate integration-test tree |

Indicative normalized throughput (lines/second of cold build, clearly
indicative only): Blood release ~7,400 and debug ~8,000; Rust release ~440 and
debug ~1,730.

### Commands

```sh
# snapshots (both projects are git checkouts)
git -C ../instantWM-blood archive HEAD | tar -x -C "$WORK/blood"
git -C ../instantWM archive HEAD | tar -x -C "$WORK/rust"

# Blood (from $WORK/blood/instantwm)
rm -rf .blood
BLOOD_CC=clang-19 blood build instantwm.main --release   # cold
printf '\n// edit\n' >> core/types.blood && BLOOD_CC=clang-19 blood build instantwm.main --release  # warm (content edit; Blood keys on content)
BLOOD_CC=clang-19 blood build instantwm.main --release   # no-op
# ... and the same without --release for the dev profile

# Blood tests (from $WORK/blood/instantwm after warming the store)
../scripts/test.sh vm
../scripts/test.sh native

# Rust (unchanged numbers; commands kept for reference from $WORK/rust)
cargo build --offline
touch src/model.rs && cargo build --offline
cargo build --release --offline
```

### Fairness caveats

- Different languages and toolchains: Blood 0.0.22 (own backend, no LLVM) vs
  Rust 1.100.1/LLVM. This compares developer experience, not compiler quality.
- Blood reuses a precompiled std store from the global Blood install, so its
  "cold" build excludes std. Rust's cold build compiles ~250 registry/git
  dependencies (the cargo registry was populated; `--offline` after one
  initial fetch of the pinned smithay commit).
- The projects differ in size and maturity: the Rust WM is 1.9x the Blood
  `.blood` code by lines (and 5.2x at the old 26.7k-line snapshot) and carries
  a heavier trait/dependency surface; the port keeps growing.
- LOC normalization is indicative at best: per-line cost varies by language,
  Rust's LOC denominator includes dependency build time while its numerator
  does not, and Blood's numerator excludes std.
- Shared machine: Blood was re-measured under load average 11-27 (concurrent
  agent work), the Rust numbers under load 1.4-6.5; single runs can swing by
  tens of percent. No Rust release binary was run - this is a timing
  benchmark only.
