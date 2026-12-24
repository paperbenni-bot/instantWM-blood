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

## Compilation benchmark

Wall-clock build times of the Blood port against the Rust original, measured on
2026-12-23 on a shared 32-vCPU AMD EPYC-Rome (KVM) machine. Blood was
benchmarked from a clean snapshot of commit `5fc9a04` (`git archive HEAD`,
never the working tree); Rust from `dc30735` (`dev`). Every scenario ran in a
freshly extracted copy and was timed with `/usr/bin/time -v`; `uptime` was
recorded around each run (load average 1.4-6.5 - other jobs share the machine,
so treat differences under ~20 % as noise). Reproduce with
[`scripts/bench-builds.sh`](scripts/bench-builds.sh).

### Machine and toolchains

| | |
|---|---|
| CPU | AMD EPYC-Rome, 32 vCPUs (KVM), 1 thread/core |
| Memory | 62 GiB |
| OS | Ubuntu 24.04.5 LTS, Linux 6.8.0-155 |
| Blood | 0.0.19 (`#5e13f0cd`, store vintage `#c0ae8ad1`), `BLOOD_CC=clang-19` |
| C compiler | clang 19.1.1 |
| Rust | cargo/rustc 1.100.1 |

### Results

Best of two runs unless noted; in the last column > 1 means Rust is slower.

| Scenario | Blood | Rust | Rust / Blood |
|---|---:|---:|---:|
| Cold build, debug (`blood build` / `cargo build`) | 6.8 s | 80.8 s | 11.9x |
| Cold build, release | 6.7 s | 318.3 s (5:18) | 47.4x |
| Warm build, one file touched | 1.6 s | 8.6 s | 5.5x |
| Warm build, one file touched, release | 1.6 s | 276.3 s (4:36) | 175x |
| No-op rebuild | 1.5 s | 0.2 s | 0.13x |
| No-op rebuild, release | 1.6 s | 0.2 s | 0.15x |

The last two rows are the one place Rust wins: `blood build` re-links even when
nothing changed, so its incremental floor is ~1.5 s, while cargo's is ~0.2 s.
On an actual edit Blood is still 5.5x faster in debug and ~175x faster in
release.

The Rust release build finished well inside the 20-minute budget (5:18). Its
release profile (`lto = true`, `codegen-units = 1`, `strip = true`) makes the
final LTO link dominate: touching one file still costs ~4.6 min.

Raw runs: Blood release cold 6.75/6.71 s, debug cold 6.81/6.95 s, warm
1.55-1.76 s. Rust debug cold 83.9 s (first run, included a one-time git
dependency fetch), 44.3 s (best observed, through the mise `mbx` build cache)
and 80.8 s (clean re-run). Rust release cold 311.9 s (`mbx`) / 318.3 s (clean),
release warm 301.0 s / 276.3 s. One `mbx`-wrapped no-op release run took 4:56
because that cache's GC evicted artifacts mid-run; the clean no-op is 0.2 s.
The table uses the clean runs.

### Lines of code

| | Lines | What |
|---|---:|---|
| Blood | 26,753 | `*.blood` in `instantwm/` at `5fc9a04`, tests included |
| Blood (C hosts) | 11,116 | `*.c` + `*.h` (X11/Wayland hosts) |
| Rust | 139,606 | `src/**/*.rs` at `dc30735`, inline tests included |
| Rust (tests/) | 1,462 | separate integration-test tree |

Indicative normalized throughput (lines/second of cold build, clearly
indicative only): Blood release ~4,000 and debug ~3,900; Rust release ~440 and
debug ~1,730.

### Commands

```sh
# snapshots (both projects are git checkouts)
git -C ../instantWM-blood archive HEAD | tar -x -C "$WORK/blood"
git -C ../instantWM archive HEAD | tar -x -C "$WORK/rust"

# Blood (from $WORK/blood/instantwm)
rm -rf .blood
BLOOD_CC=clang-19 blood build instantwm.main --release   # cold
touch types.blood && BLOOD_CC=clang-19 blood build instantwm.main --release  # warm
BLOOD_CC=clang-19 blood build instantwm.main --release   # no-op
# ... and the same without --release for the dev profile

# Rust (from $WORK/rust; ~/.cargo/bin/cargo bypasses the mise/mbx cache)
cargo build --offline                          # cold debug
touch src/model.rs && cargo build --offline    # warm debug
cargo build --offline                          # no-op
cargo build --release --offline                # cold release
touch src/model.rs && cargo build --release --offline   # warm release
```

### Fairness caveats

- Different languages and toolchains: Blood 0.0.19 (own backend, no LLVM) vs
  Rust 1.100.1/LLVM. This compares developer experience, not compiler quality.
- Blood reuses a precompiled std store from the global Blood install, so its
  "cold" build excludes std. Rust's cold build compiles ~250 registry/git
  dependencies (the cargo registry was populated; `--offline` after one
  initial fetch of the pinned smithay commit).
- The projects differ in size and maturity: the Rust WM is 5.2x the Blood port
  by lines and carries a heavier trait/dependency surface; the port is still
  growing.
- LOC normalization is indicative at best: per-line cost varies by language,
  Rust's LOC denominator includes dependency build time while its numerator
  does not, and Blood's numerator excludes std.
- Shared machine: all numbers are wall clock under load average 1.4-6.5;
  single runs can swing by tens of percent. No Rust release binary was run -
  this is a timing benchmark only.
