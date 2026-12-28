# Runtime benchmarks

Performance harness for the instantWM Blood port. Everything here is new
files only: the benchmarks never change WM behaviour. The one exception is
the round-trip counters in the Blood hosts (`wm_round_trips` in
`backend/x11/x11_core_host.blood`, `wmwl_round_trips` in
`backend/wayland/core_host.blood` plus their service declarations) - counter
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

## Running

The full harness (clean snapshot, all layers, writes `docs/notes/RUNTIME-PERF.md`):

```sh
scripts/bench-runtime.sh
```

Against a previous run (exits non-zero on a >20% regression):

```sh
BENCH_BASE=docs/notes/RUNTIME-PERF.base.md scripts/bench-runtime.sh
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
  `docs/notes/RUNTIME-PERF.md`).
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
   `cp docs/notes/RUNTIME-PERF.md docs/notes/RUNTIME-PERF.base.md`.
3. Later runs: `BENCH_BASE=docs/notes/RUNTIME-PERF.base.md scripts/bench-runtime.sh`.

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
reason in `docs/notes/RUNTIME-PERF.md`.

## Visibility and tag lookup

Run from `instantwm/` with the shared store.

```sh
BLOOD_CC=clang-19 blood bench --db ../.blood --samples 9 --warmup-ms 100 --min-ms 100 bench/tags_bench.blood
```

On Blood 0.0.23 at -O3, the 20-client visibility projection took a median
215.4 ns versus 221,357 ns for the implementation from `3b1d9e2`. Both ran
in one benchmark binary with an empty animation queue and consumed the
window id, width, border and visibility of each result. The old path cloned
the core state and searched the model for each client. The new path borrows
the owning monitor during traversal and indexes live borders once. This
measurement excludes drawing, IPC and host calls. The two tag lookups
together took 2.44 ns versus 9.25 ns in separate runs cycling 21 tags.

[The frame model](../runtime/visibility_model_tests.blood) requires exhaustive
exploration of 128 combinations of fullscreen, overview, active transition,
cached geometry, tag selection, sticky and hidden state. It checks both
plans against expected entries for two monitors. The second monitor keeps
a fullscreen window with stale animation data. Arbitrary monitor counts,
protocol ordering and GPU rendering remain outside this model.

## Split traversal, focus and animation queue

Local Blood 0.0.23 release medians in ns/iteration, seven samples with
`--warmup-ms 60 --min-ms 80`. These measure individual operations. They
do not measure frame latency or pointer motion.

| Operation | Before | After |
| --- | ---: | ---: |
| Assign 4 windows | 391.9 | 188.3 |
| Assign 16 windows | 2,006.3 | 530.4 |
| Assign 64 windows | 28,855 | 1,422.8 |
| Resolve most recent focus | 8,250.3 | 770.7 |
| Resolve requested focus | 8,010.0 | 737.7 |
| Commit focus | 1,572.9 | 1,564.9 |
| Animation queue | 1,125.7 | 960.9 |

The largest gains came from borrowing the split tree and focus state.
Focus commit was essentially unchanged. The bounded tests cover pixel
partitioning, modal graphs and animation lifecycle transitions. They
cannot establish equivalence for arbitrary trees or event sequences.

## Pointer targeting

Run `blood bench --db ../.blood --samples 7 --warmup-ms 60 --min-ms 80 -k pointer_targets bench/focus_bench.blood`
from the package. One iteration checks eight tile centres and one desktop
point. Local median time fell from 5,993 to 289 ns per sweep when only
overlapping clients and overview cards needed a stack projection. This
measures Blood root lookup alone. It excludes native event dispatch, the
Wayland surface tree and the overlapping case.

The [pointer model](../runtime/visibility_model_tests.blood) checks both
single and overlapping hits in 64 configurations. Each trace switches
tags and back, then removes one window. It varies creation order, requested
focus, fullscreen, sticky and hidden state, and which window is removed.

## Resize handles

`bench_resize_handles_64` queries all four handles for window 162 in a
64-window master-stack layout. With seven samples, 60 ms warmup and 80 ms
minimum measurement, the median fell from 7,669 ns to 14.4 ns after replacing
four cloned searches with one borrowed traversal. The reverse search reaches
this particular leaf early. This measures a favorable hover query, and other
positions can still require a full traversal. The differential test compares
all leaves and an absent window against independent side searches.

## Drag insertion targets

Run `blood bench --db ../.blood --samples 5 --warmup-ms 5 --min-ms 10 bench/layout_heavy_bench.blood`.
On the development VM, the median for enumerating 64-window master-stack
targets fell from 96.1 to 63.2 ms. Enumerating and planning the first two
targets fell from 98.3 to 64.0 ms. Treat these as local measurements.

The planner removes the source once and resolves original child ranges on
cache misses. It checks all constraints but only records the requested slot.
The [differential tests](../layout/insertion_targets_tests.blood) compare
ordered targets with the full planner, including a six-leaf case where the
old cache conflated distinct targets under a common ancestor. They compare
the projected slot and fit flag against full layout for all 16 subsets of
four minimum hints, three work areas and five queries including an absent ID.
