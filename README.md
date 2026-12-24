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
├── STATUS.md, TECH-DEBT.md, C-AUDIT.md, PARITY.md, PROTOCOLS.md
├── docs/                  # architecture map, audit, backlog, perf/QA notes
│   ├── CODEMAP.md         # file map, data flow, host boundaries, recipes
│   └── READABILITY-AUDIT.md
├── instantwm/             # the WM package (entry: instantwm.main)
│   ├── package.blood      # manifest (deps: toml; test: verify; C hosts)
│   ├── main.blood, session.blood, config_load.blood
│   ├── core/              # types, model, core_state, keyboard, startup
│   ├── layout/            # split tree, presets, insertion targets, arrange
│   ├── wm/                # actions, focus, tags, rules, manage, floating,
│   │                      # overview, menus, desktop
│   ├── config/            # typed config, themes, TOML decode, runtime keys
│   ├── runtime/           # event loop, Backend/TextMetrics services, mouse/drag
│   ├── backend/           # X11/Wayland/DRM backends, host services, tray/selection
│   ├── ui/                # bar scene/runtime, paint list, status, tray menu
│   ├── ipc/               # JSON IPC protocol, server, instantwmctl client
│   ├── systray/           # icon theme lookup
│   ├── dbus*.blood, portal.blood, sni.blood, wayland_drm.blood
│   ├── x11_*.c, wayland_*.c, x11_host.h, wayland_host.h, dbus_host.c
│   ├── bench/, fuzz/      # benchmarks and stress tests
│   └── *_tests.blood      # tests (shared fixtures: test_fixtures_tests.blood)
├── ctl/                   # standalone instantwmctl package
└── scripts/               # worktree helper, screenshot harness, benchmarks
```

See [`docs/CODEMAP.md`](docs/CODEMAP.md) for the per-file map, event/effect
flow, C host boundaries and "how to change X" recipes.

## Building

Requires Blood 0.0.22+ (run `blood pkg update` after a toolchain bump) and Clang 16+ (19 recommended):

```sh
blood check
blood lint                        # soundness/style/dead-code lints (0.0.21+)
blood test --engine vm            # fast, no display needed
blood run --release               # start on X11 (uses $DISPLAY)
blood run --release --backend nested  # inside another Wayland compositor
```

Native tests (X11/Wayland hosts) run under Xvfb:

```sh
xvfb-run -a -s "-screen 0 1280x800x24" blood test --release --engine native
```

Contributors and agents: start with [`AGENTS.md`](AGENTS.md) and
[`docs/CODEMAP.md`](docs/CODEMAP.md). Worktrees share the main build store via
`BLOOD_CC=clang-19 blood <verb> --db <main-repo>/.blood` (see
[`scripts/README.md`](scripts/README.md)).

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
re-measured on **2026-12-24**. Blood was benchmarked from a clean snapshot of
commit `bf6adb3` (`git archive HEAD`, never the working tree) with Blood
0.0.22; the Rust compilation numbers are the unchanged 2026-12-23 run of
`dc30735` (`dev`) and were not re-run. Every Blood scenario ran in a freshly
extracted copy and was timed with `/usr/bin/time`; `uptime` was recorded
around each run (load average 11-27 during this run - several agent test rigs
were active on the same machine, so treat differences under ~20 % as noise
and the Blood timings as an upper bound). Reproduce the build timings with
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
means Rust is slower. Blood at `bf6adb3` vs Rust at `dc30735`.

| Scenario | Blood | Rust | Rust / Blood |
|---|---:|---:|---:|
| Cold build, debug (`blood build` / `cargo build`) | 12.9 s | 80.8 s | 6.3x |
| Cold build, release | 13.7 s | 318.3 s (5:18) | 23x |
| Warm build, one file touched | 2.3 s | 8.6 s | 3.7x |
| Warm build, one file touched, release | 2.8 s | 276.3 s (4:36) | 100x |
| No-op rebuild | 2.4 s | 0.2 s | 0.08x |
| No-op rebuild, release | 2.2 s | 0.2 s | 0.09x |

The last two rows remain the one place Rust wins: `blood build` re-links even
when nothing changed, so its incremental floor is ~2.2-2.4 s (up from ~1.5 s
at `5fc9a04`); cargo's is ~0.2 s. On an actual edit Blood is still 3.7x faster
in debug and ~100x faster in release.

Raw Blood runs (best-of-two table above): release cold 19.71/13.72 s, release
warm 2.76/3.21 s, release no-op 2.16/2.32 s, debug cold 13.58/12.91 s, debug
warm 2.47/2.34 s, debug no-op 2.36/2.41 s. (The first cold release run warmed
the global package cache; the second matches the old protocol.) The Rust raw
runs are unchanged: debug cold 80.8 s (clean re-run; 44.3 s via the mise
`mbx` cache), release cold 318.3 s clean / 311.9 s `mbx`, release warm 276.3 s
clean / 301.0 s `mbx`, no-op 0.2 s.

### Test times (Blood)

Clean snapshot of `bf6adb3`, warmed store, two runs (median identical to
~0.1 s). Load average 11-20 during the test runs (other agent rigs active).

| Command | Median | Counts (picked / passed / refused) | Previous (0.0.19, 747 tests) |
|---|---:|---|---:|
| `blood check` (no-op) | 0.03 s | - | 0.02 s |
| `blood build --release` (no-op) | 2.6 s | - | 1.64 s |
| `blood build --release` (one `.blood` edited) | 2.3 s | - | 1.66 s |
| `blood test --engine vm` | 128.6 s | 1124 / 779 / 345 | 65.15 s (590 passed) |
| `blood test --release --engine native` (Xvfb) | 51.8 s | 1124 / 1112 / 12 | 27.70 s (735 passed) |
| native, single target `backend/x11_backend.blood` | 17.7 s | 83 / 81 / 2 | 6.52 s (30 passed) |

The suite grew from 747 picked tests (590 executed on VM, 735 on native) to
1124 picked (779 executed on VM, 1112 on native). Wall time grew 1.97x for VM
(110 -> 165 ms per executed test) and 1.87x for native (37.7 -> 46.6 ms per
executed test); the rest is test count and the larger Blood code emitted per
test build. The native suite still exits with status 2 because 12 tape/fuzz
tests are refused on the native engine; 0 tests fail.

### Lines of code

| | Lines | What |
|---|---:|---|
| Blood | 73,839 | `*.blood` in `instantwm/` at `bf6adb3`, tests included (was 26,753 at `5fc9a04`, 2.76x) |
| Blood (hand-written C hosts) | 34,923 | `*.c` + `*.h`, excluding generated protocol bindings (was 11,116) |
| Blood (generated protocol code) | 43,583 | `*-protocol.c` / `*-protocol.h` from wayland-scanner (not counted in the old 11,116) |
| Rust | 139,606 | `src/**/*.rs` at `dc30735`, inline tests included |
| Rust (tests/) | 1,462 | separate integration-test tree |

Indicative normalized throughput (lines/second of cold build, clearly
indicative only): Blood release ~5,400 and debug ~5,700; Rust release ~440 and
debug ~1,730.

### Commands

```sh
# snapshots (both projects are git checkouts)
git -C ../instantWM-blood archive HEAD | tar -x -C "$WORK/blood"
git -C ../instantWM archive HEAD | tar -x -C "$WORK/rust"

# Blood (from $WORK/blood/instantwm)
rm -rf .blood
BLOOD_CC=clang-19 blood build instantwm.main --release   # cold
printf '\n// edit\n' >> types.blood && BLOOD_CC=clang-19 blood build instantwm.main --release  # warm (content edit; Blood keys on content)
BLOOD_CC=clang-19 blood build instantwm.main --release   # no-op
# ... and the same without --release for the dev profile

# Blood tests (from $WORK/blood/instantwm after warming the store)
blood test --engine vm
xvfb-run -a -s "-screen 0 1280x800x24" blood test --release --engine native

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
