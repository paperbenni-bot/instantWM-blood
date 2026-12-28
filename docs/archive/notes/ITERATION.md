# Iteration time: where an agent loop actually spends its seconds

Measured 2026-12-23 on a clean snapshot of HEAD `5f8c2b1` (the Wayland host has
already been split into `wayland_*.c`). The question: **do the C host shims
dominate agent-loop time, and would moving C to Blood be needed to exploit
Blood's incremental compilation?**

Short answer: **no.** In a normal loop (edit one `.blood` file → `check` →
`test` → `build`) C compilation is about **1 %** of the wall clock with the VM
test lane and about **3 %** with the native test lane. Test execution dominates.
Blood's incremental compilation already handles `.blood` edits in ~0.1 s; C only
matters when you edit C, and even then one file costs at most ~0.7 s.

Reproduce with [`scripts/bench-iteration.sh`](../../../scripts/bench-iteration.sh).

## Refresh 2026-12-24 (`bf6adb3`, Blood 0.0.22)

The suite and codebase grew substantially since the 2026-12-23 measurement
(`5f8c2b1`: 747 picked tests, 26,753 `.blood` lines). Re-measured on a clean
snapshot of `bf6adb3` (73,839 `.blood` lines, 1124 picked tests), 32-vCPU
EPYC-Rome, Blood 0.0.22, clang 19.1.1. **Load average was 11-27** during the
run (concurrent agent rigs), so these are upper bounds and are not directly
comparable with the load-2-7 numbers below; the compile-side Rust numbers
were not re-run (see README). Two runs each; values are medians (both runs
within ~0.1 s except cold builds, where best-of-two is reported in README).

| Command | State | Median | Notes |
|---|---|---:|---|
| `blood check` | no-op | **0.03** | |
| `blood build instantwm.main --release` | no-op | **2.6** | (2.45 / 2.76 s) |
| `blood build instantwm.main --release` | `ui/paint.blood` edited | **2.3** | (2.21 / 2.49 s) |
| `blood build instantwm.main --release` | cold | **13.7** | best-of-two (19.71 / 13.72 s) |
| `blood build instantwm.main` | cold | **12.9** | best-of-two (13.58 / 12.91 s) |
| `blood build instantwm.main` | warm, one edit | **2.3** | (2.47 / 2.34 s) |
| `blood test --engine vm` | no-op | **128.6** | 1124 picked, 779 executed/passed, 345 refused |
| `blood test --release --engine native` | no-op (Xvfb) | **51.8** | 1124 picked, 1112 executed/passed, 12 refused |
| native, single target `backend/x11/x11_backend.blood` | no-op (Xvfb) | **17.7** | 83 picked, 81 passed, 2 refused |

Per executed test: VM went from 110 ms to 165 ms (1.97x wall time for 1.32x
tests); native from 37.7 ms to 46.6 ms (1.87x wall time for 1.51x tests).
The native suite still exits 2 due to refused (VM-only) tests, 0 failures.

## Refresh 2026-12-25 (`d717177`, Blood 0.0.22)

The port grew again (adversarial X11/Wayland harnesses, portal backend,
M8 gestures/hot corners, animations, touch/tablet wiring, output projection,
wallpaper manager, logging, and many test suites). Re-measured on a clean
snapshot of `d717177` with Blood 0.0.22, clang 19.1.1, 32-vCPU EPYC-Rome.
Load average during the runs was **3.3-7.0** (lower than the 11-27 of the
`bf6adb3` refresh), so cold-build improvements are partly lower contention;
treat differences under ~20 % as noise. Rust numbers were not re-run.

| Command | State | Median | Notes |
|---|---|---:|---|
| `blood check` | no-op | **0.03** | |
| `blood build instantwm.main --release` | no-op | **2.46** | relink floor (2.45 / 2.48 implied by no-op runs; build script no-op 2.50/2.57) |
| `blood build instantwm.main --release` | cold | **14.6** | best-of-two (19.10 / 14.59 s); first run warms package cache |
| `blood build instantwm.main` | cold | **13.5** | best-of-two (13.78 / 13.54 s) |
| `blood build instantwm.main` | warm, one edit | **2.46** | (2.46 / 2.51 s) |
| `blood build instantwm.main --release` | warm, one edit | **2.94** | (2.94 / 2.97 s) |
| `blood test --engine vm` | no-op | **183.7** | 1489 picked, 975 executed/passed, 514 refused (184.25 / 183.19 s) |
| `blood test --release --engine native` | no-op (Xvfb) | **91.2** | 1489 picked, 1477 executed/passed, 12 refused (91.02 / 91.45 s) |
| native, single target `backend/x11/x11_backend.blood` | no-op (Xvfb) | **63.8** | 120 picked, 118 passed, 2 refused |

Per executed test: VM 165 -> 188 ms (1.43x wall time for 1.25x tests); native
46.6 -> 61.8 ms (1.76x wall time for 1.33x tests). The native suite still
exits 2 due to refused (VM-only) tests, 0 failures.

Lines at `d717177`: **108,133** `.blood` lines (was 73,839 at `bf6adb3`),
**51,472** hand-written C/host+harness lines (was 34,923), **49,780**
generated protocol lines (was 43,583). Raw build logs are in
`/home/benjamin/stuff/.tmp/bench-final/logs/`.

## Environment and method

| | |
|---|---|
| CPU | AMD EPYC-Rome, 32 vCPUs (KVM), load average 2-7 during runs |
| OS | Ubuntu 24.04, Linux 6.8 |
| Blood | 0.0.20 (`#46d1449e`, store vintage `#c0ae8ad1`) |
| C compiler | clang 19.1.1 (`BLOOD_CC=clang-19`) |
| Linker | `ld.lld-18` (Blood invokes it directly) |

- Every scenario runs in one `git archive HEAD` snapshot under
  `/tmp/opencode/…`, never the working tree, so other agents' uncommitted work
  and stale artifacts cannot skew the numbers.
- The Blood store is warmed once (`blood build --release`, then `blood check`)
  before anything is timed.
- Wall clock via `/usr/bin/time -f %e`, two runs per scenario, median reported.
  The machine is shared: differences under ~0.2 s are noise.
- An "edit" appends a comment line (or bumps the manifest version). A bare
  `touch` is **not** an edit: Blood keys on content, so `touch` changes nothing
  (`blood check` after `touch` is 0.02-0.05 s, same as no-op).

## 1. Command matrix

All values in seconds, median of 2 runs, from `instantwm/`:

| Command | State | Median | Notes |
|---|---|---:|---|
| `blood check` | no-op | **0.02** | first check in a fresh checkout is ~4.9 s (one-time cache fill) |
| `blood check` | `ui/paint.blood` edited | **0.04** | |
| `blood check` | `core/types.blood` edited | **0.05** | |
| `blood build instantwm.main --release` | no-op | **1.64** | relink floor |
| `blood build … --release` | `ui/paint.blood` edited | **1.66** | within noise of no-op |
| `blood build … --release` | `core/types.blood` edited | **1.65** | shared core file, still noise |
| `blood build … --release` | `x11_host.c` edited | **1.65** | x11_host.c is compiled on *every* build anyway |
| `blood build … --release` | largest `wayland_*.c` edited | **1.78** | vs 1.74 no-op in the same run; compile is parallel with x11_host.c |
| `blood build … --release` | `package.blood` version bumped | **1.70** | manifest change does **not** force a rebuild |
| `blood test --engine vm` | no-op | **65.15** | picked 747, executed 590, refused 157 |
| `blood test --engine vm` | `ui/paint.blood` edited | **66.45** | same 590 executed: unchanged tests are *not* skipped |
| `blood test --release --engine native` | no-op | **27.70** | picked 747, executed 735, refused 12 |
| `blood test --release --engine native` | `ui/paint.blood` edited | **28.33** | same 735 executed |
| native, single target `backend/x11/x11_backend.blood` | 2 runs | **6.52** | 32 picked, 30 executed, 2 refused; 10.49 s first (compiles the cohort), 2.55 s warm |

Both test lanes re-run every test on every invocation (no verdict reuse was
observed): the counts are identical before and after an edit. VM executes 590
tests in ~65 s; native executes 735 in ~28 s. The full native suite exits with
status 2 because 12 tape/property tests are refused on the native engine - 0
tests fail.

## 2. Stage attribution (Blood `--self-profile`)

Shares are from the profiled runs (self-profile adds overhead; use it for the
split, not the absolute times).

| Lane | Stage | Time | Share |
|---|---|---:|---:|
| `blood build --release`, no-op | **link** (C compile + preprocess + `ld.lld`) | 1.20 s | 63 % |
| | emit (Blood codegen) | 0.39 s | 21 % |
| | check + stage + render + store I/O | ~0.30 s | 16 % |
| `blood test --engine vm` | **test_run** (test bodies) | 62.7 s | 81 % |
| | dispatch (VM scheduling) | 9.0 s | 12 % |
| | check (one-time in that checkout) | 5.0 s | 6 % |
| | compilation | ~0 s | 0 % |
| `blood test --release --engine native` | **test_run** | 14.0 s | 48 % |
| | **link** (12 cohort binaries, ~0.75 s each) | 9.0 s | 31 % |
| | emit | 3.5 s | 12 % |
| | dispatch | 2.1 s | 7 % |

The build's "link" stage is not only the linker. `strace` shows every build
spawns clang three times to preprocess `x11_host.c` and once to compile it
(`-c`, `-O3 -march=x86-64-v3`), plus one `ld.lld-18`. With `x11_host.c` at
0.625 s for `-c` and ~0.2 s for the preprocessing, roughly 0.8 s of the 1.2 s
link stage is C work; only ~0.4 s is the actual link.

## 3. C attribution

Each source compiled alone with the exact flags Blood passes to clang
(captured with `strace`: `--target=x86_64-unknown-linux-gnu -O3 -std=c11
-march=x86-64-v3` plus the package include paths - `-O3`, Blood's release
optimization, not `-O2`), median of 2:

| Source | Lines | Seconds |
|---|---:|---:|
| `x11_host.c` | 2205 | 0.625 |
| `wayland_core.c` | 593 | 0.315 |
| `wayland_hostwin.c` | 678 | 0.325 |
| `wayland_surface.c` | 636 | 0.270 |
| `wayland_xdg.c` | 813 | 0.305 |
| `wayland_input.c` | 439 | 0.250 |
| `wayland_desktop.c` | 738 | 0.310 |
| `wayland_data.c` | 730 | 0.335 |
| `wayland_extra.c` | 724 | 0.255 |
| `wayland_render.c` | 661 | 0.330 |
| `wayland_bar.c` | 458 | 0.335 |
| `wayland_xwayland.c` | 1734 | 0.635 |
| `wayland_window.c` | 212 | 0.235 |
| `wayland_tests.c` | 1320 | 0.435 |
| `wayland_drm.c` | 1459 | 0.680 |
| `protocols/wayland_protocols.c` | 464 | 0.060 |
| `dbus_host.c` | 844 | 0.190 |
| 9 generated protocol files | 831 | 0.505 total |
| **All C sources** | 15.5k | **6.40 total** |

The largest single translation unit is `wayland_drm.c` at 0.68 s
(`wayland_xwayland.c` is the longest at 1734 lines, 0.635 s). C compiles run in
parallel, so one changed Wayland file is mostly hidden behind the 0.625 s
`x11_host.c` compile that happens anyway.

## 4. Agent-loop composition

"Edit one `.blood` file → check → test → build", using medians:

| Step | VM test lane | Native test lane |
|---|---:|---:|
| `blood check` | 0.02 s | 0.02 s |
| `blood test` | 65.15 s | 27.70 s |
| `blood build --release` | 1.64 s | 1.64 s |
| **Total** | **66.8 s** | **29.4 s** |

| Component | VM lane | Native lane |
|---|---:|---:|
| Test execution + dispatch | ~63-65 s (**~95-98 %**) | 14.0 s + 2.1 s (~55 %) |
| Linking (app + test cohorts) | ~0.4 s (~0.6 %) | 0.4 + 9.0 s (~32 %) |
| Blood compilation (check + emit) | ~0.45 s (~0.7 %) | ~4.0 s (~14 %) |
| C compilation (x11_host.c floor) | ~0.8 s (**~1.2 %**) | ~0.8 s (**~3 %**) |

For comparison, a build-only loop is the one place C is large:
`blood build` no-op is 1.64 s, of which ~0.8 s is C (≈49 %), ~0.45 s Blood
codegen, ~0.4 s linker. For reference, at the pre-split HEAD (`3101a21`,
`wayland_host.c` at 13.4k lines) editing that one file cost 4.08 s median
build (link stage 3.17 s, C compile 2.79 s) - C was 68 % of the build. After
the split the largest Wayland file is ~0.7 s and overlaps with `x11_host.c`.

## Conclusions

- **The C host shims do not dominate agent-loop time.** They are ~1 % of a
  VM-test loop and ~3 % of a native-test loop. The dominant cost is running the
  test suite: every invocation executes all 590 (VM) or 735 (native) tests,
  with no reuse of unchanged results. The VM lane spends ~87 % of its time in
  test bodies; the native lane spends ~48 % in test bodies and ~31 % linking
  its 12 cohort binaries.
- **Moving C to Blood is not needed to exploit incremental compilation.**
  Blood's incremental path is already fast: `check` is 0.02-0.05 s and a
  `.blood` edit adds ~0.1 s or less to a build, even for `core/types.blood`.
  Eliminating all C could remove at most the ~0.8 s per-build C floor
  (`x11_host.c` is recompiled on *every* build, even no-op) plus up to ~0.7 s
  when one Wayland file changes - against a 29-67 s loop, that is noise. It
  would matter for a build-only loop (1.6 s → maybe ~0.8 s), not for the agent
  loop.
- **The real levers** are (a) test selection/cohorting and verdict reuse -
  both lanes re-run everything - (b) the 12 native cohort links (~9 s), and
  (c) the unconditional `x11_host.c` recompile plus mandatory relink that set
  the ~1.6 s build floor.

## Caveats

- Shared machine, load average 2-7 on 32 vCPUs: wall-clock noise is ±10-20 %;
  medians of 2 runs are coarse.
- HEAD moved during the session (another agent committed the Wayland split);
  all final numbers are from `5f8c2b1`.
- The suite grew during the session (720 tests at the earlier HEAD, 747 at
  `5f8c2b1`), so test times are not directly comparable with older numbers.
- `blood test --engine vm` is slower than the native lane here: VM interprets
  the property/tape tests that native refuses.
- Native tests need Xvfb; the suite exits 2 because of refused tests, not
  failures.
