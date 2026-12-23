# AGENTS.md - working on instantWM-blood

This project is heavily AI-driven. Optimise for *verifiable* changes: small
commits, tests that prove behaviour, and documentation that lets the next
agent resume without re-deriving context.

## Layout

- `instantwm/` - the WM package (`package.blood`, entry `instantwm.main`).
  Subdirectories group by subsystem: `core/`, `layout/`, `wm/`, `config/`,
  `ui/`, `ipc/`, `runtime/`, `backend/`, `bench/`, `fuzz/`, `systray/`.
  C hosts live at the package root: `x11_*.c`, `wayland_*.c`, `dbus_host.c`.
- `ctl/` - the `instantwmctl` client package.
- Docs: `README.md`, `STATUS.md` (current state), `PARITY.md` (Rust->Blood
  audit), `PROTOCOLS.md` (Wayland protocol checklist), `PERF-NOTES.md`,
  `FOOT-NOTES.md`, `docs/ITERATION.md`, `docs/RUNTIME-PERF.md`.

## Build and test

Blood 0.0.20+ is required (`blood --version`). Use `BLOOD_CC=clang-19` and
have `lld` installed (see STATUS.md for the 0.0.19 TLS workaround).

```sh
blood check                                   # fast type/ownership gate
blood test --engine vm                        # core logic, no display
xvfb-run -a blood test --release --engine native   # hosts, pointers, RandR
blood test --release --engine native instantwm/layout        # one subtree
BLOOD_CC=clang-19 scripts/bench-iteration.sh   # build/test timings
BLOOD_CC=clang-19 scripts/bench-runtime.sh     # runtime perf + round-trip gate
scripts/capture_scenarios.sh DIR && scripts/analyze_screenshots.py DIR
```

## Verification gates for a change

1. `blood check` clean at the workspace root.
2. The relevant tests, and the full VM suite before committing.
3. Native suite (Xvfb) for anything touching a backend, pointer, font or
   host C code.
4. Pure logic in the core: add property tests (`pkg/verify`) or model checks
   for state machines. Existing models live in `wm/verify_model_tests.blood`,
   `ui/verify_paint_tests.blood`, `layout/verify_border_tests.blood`,
   `runtime/hover_model_tests.blood`.
5. Round-trip/perf-sensitive changes: run the runtime perf gate.
6. Visual/bar changes: the screenshot harness (heuristics, not eyeballing).

## Conventions

- Blood style: no `let mut` (locals are `let`), no imports (fully qualified
  names), `mut`/`move` repeated at call sites, one `namespace instantwm` per
  file, effects declared in `needs { .. }` and failures in `fails { .. }`.
- Backends implement the `Backend` effect service; tests `provide` a fake.
  Never call C directly from policy code - go through a service.
- The C hosts are the platform layer. Keep them thin: move pure state
  machines to Blood when they are memory-safe data transformations, keep
  resource lifetimes, fds, GL, xcb and DRM in C. Split large C files by
  concern (see `wayland_host.h`'s module map) with a private header.
- Document deliberate divergences from the Rust original in the code and in
  `PARITY.md`; mark unverified hardware paths `TODO(hw)`.
- Commit in coherent, verified steps and push immediately (the maintainer's
  rule) unless the commit is expected to be squashed.
- When several agents run concurrently, assign disjoint file sets. Shared
  files (`package.blood`, `runtime.blood`) are the usual conflict source:
  either serialize them or stage a partial version with `git hash-object` +
  `git update-index --cacheinfo` as done for the X11 split.

## External references

- Rust original: `../instantWM` (a few metres away on disk).
- Blood: https://blood-lang.org, repo https://github.com/anomalyco/blood
  (`blood guide`, `blood map --sig`, skills under `skills/blood/`).
