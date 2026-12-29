# Runtime benchmarks

Performance harness for the instantWM Blood port. Everything here is new
files only: the benchmarks never change WM behaviour. The one exception is
the round-trip counters in the Blood hosts (`wm_round_trips` in
`backend/x11/x11_core_host.blood`, `wmwl_round_trips` in
`backend/wayland/core/core_host.blood` plus their service declarations) - counter
increments only.

| File | What it measures |
|---|---|
| `layout_bench.blood` | `LayoutTree` assign / insert_auto / reconcile / insertion targets + plan for 4/16 windows, resize handles for 64 |
| `layout_heavy_bench.blood` | 64-window target enumeration and materialization of the first two plans |
| `tags_bench.blood` | view / toggle / shift / distribute on a 20-tag monitor with 20 clients |
| `focus_bench.blood` | focus resolve (MRU and requested) and commit on 8 clients |
| `bar_bench.blood` | bar snapshot, paint list and the combined frame with `TextMetrics.Approx` |
| `ipc_bench.blood` | IPC request JSON decode and `handle_query` routing |
| `events_bench_tests.blood` | event-loop throughput through `Runtime.handle_event` with `FakeBackend`: ns/event and heap allocations per 1000 events |
| `x11_roundtrip_tests.blood` | synchronous X round trips for focus, arranging 20 windows and a tag switch (Xvfb) |
| `wayland_roundtrip_tests.blood` | Wayland event-loop dispatches, plus parent round trips when nested under weston |
| `ffi_workload.blood` | Native bar/x11/cursor/gpu FFI, host-field and GPU-work counts used by `scripts/ffi-profile.sh` |
| `gpu_workload.blood` | Headless EGL cursor-motion workload: bounded damage, direct vs retained draw calls, upload/readback budget source |

## Running

The full harness (clean snapshot, all layers, writes `docs/RUNTIME-PERF.md`):

```sh
scripts/bench-runtime.sh
```

Against a previous run (exits non-zero on a >20% regression):

```sh
BENCH_BASE=docs/RUNTIME-PERF.base.md scripts/bench-runtime.sh
```

Individual pieces:

```sh
# microbenchmarks (from instantwm/)
blood bench bench/layout_bench.blood
blood bench bench/tags_bench.blood bench/focus_bench.blood bench/bar_bench.blood bench/ipc_bench.blood
blood bench --samples 3 --warmup-ms 1 --min-ms 1 bench/layout_heavy_bench.blood

# event loop + backend round trips
blood test --release --engine native --show-output -k events bench/events_bench_tests.blood
xvfb-run -a -s "-screen 0 1280x800x24" \
  blood test --release --engine native --show-output -k roundtrip bench/x11_roundtrip_tests.blood
blood test --release --engine native --show-output -k roundtrip bench/wayland_roundtrip_tests.blood
```

## How to read the numbers

- `blood bench` reports the median ns per iteration over 15 samples of
  auto-sized batches (each `bench_*` loops on `b.step()`). Every benchmark
  folds real output into its return value (a checksum), so the optimizer
  cannot delete the measured work.
- `insert_auto_*` measures one insertion and then removes the inserted window,
  so the tree stays the same size across iterations; the removal is part of
  the number. `plan_64` plans a fixed two-target prefix of the enumerated list
  because one full list is far too slow to repeat (documented in
  `docs/RUNTIME-PERF.md`).
- The event-loop tests report `ns_per_event`, `allocs_per_1000` and
  `cost_per_1000` on stderr. Allocation counts come from
  `std.perf.heap_allocs()` deltas around each `handle_event` call; backend
  work units come from the `EbCostBackend` probe layer (one unit per emitted
  Effect, heavier fixed weights for snapshot publishing, pointer queries,
  property reads, bar paints and pointer grabs). Work-unit budgets are
  deterministic and enforced on every run (including zero backend work for the
  steady-state fullscreen game workload); timing and allocation budgets remain
  opt-in under `INSTANTWM_STRICT_PERF=1`. `blood test --show-output` prints
  these lines even on success.
- Round-trip counters are process-global and reset by the test:
  `XcbHost.round_trips()` / `XcbHost.reset_round_trips()` and the `WlHost`
  equivalents. The X11 counter ticks once per awaited xcb reply (every
  `*_reply` helper and `xcb_request_check`), the Wayland counter once per
  event-loop dispatch in `pump()` plus explicit `wl_display_roundtrip`.
- The machine is shared: treat differences below ~20% as noise, which is also
  why the regression gate uses 20%.

## Updating the baseline and budgets

1. Run `scripts/bench-runtime.sh` on a quiet machine.
2. Copy the result somewhere safe, e.g.
   `cp docs/RUNTIME-PERF.md docs/RUNTIME-PERF.base.md`.
3. Later runs: `BENCH_BASE=docs/RUNTIME-PERF.base.md scripts/bench-runtime.sh`.

The per-test budgets live next to the measurements: `EB_BUDGET_*` in
`events_bench_tests.blood`, the asserts in `x11_roundtrip_tests.blood` /
`wayland_roundtrip_tests.blood`, and the script-wide `ROUNDTRIP_BUDGET`
environment knob (default 120 round trips per operation). The in-test ceilings
are opt-in so loaded shared machines do not flake:

```sh
INSTANTWM_STRICT_PERF=1 blood test --release --engine native -k events bench/events_bench_tests.blood
INSTANTWM_STRICT_PERF=1 xvfb-run -a -s "-screen 0 1280x800x24" \
  blood test --release --engine native -k roundtrip bench/x11_roundtrip_tests.blood
```

Without `INSTANTWM_STRICT_PERF=1` the throughput and round-trip tests still
measure and print their counts (`# bench ...`, `# roundtrip ...`), but only
functional assertions run. Raise a budget only together with a documented
reason in `docs/RUNTIME-PERF.md`.

## FFI call counts

`scripts/ffi-profile.sh` builds `ffi_workload.blood` with `-DWM_FFI_COUNT` and
runs it under the `scripts/ffi-count.c` preload shim, `strace` and `perf`.
It reports shared-library FFI calls by category and symbol, generated
host-field accessor counts, file syscalls, PMU counters, and GPU transfer
bytes. The `gpu` and `gpu_retained` passes render the headless EGL cursor
workload from `gpu_workload.blood` and enforce damage, draw-call, upload,
readback and synchronization budgets on every run. See
[`docs/TESTING.md`](../../docs/TESTING.md#ffi-call-profiling).

## Historical measurements

Dated measurement notes from earlier revisions are archived in
[`docs/archive/notes/BENCH-NOTES.md`](../../docs/archive/notes/BENCH-NOTES.md).
