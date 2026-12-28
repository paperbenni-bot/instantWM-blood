# Benchmark measurement notes (historical)

Archived from `instantwm/bench/README.md`. These measurements were taken on
earlier revisions (Blood 0.0.23) and are not current; rerun the harness on
current HEAD for current numbers. Current harness instructions live in
`instantwm/bench/README.md`.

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

[The frame model](../../../instantwm/runtime/visibility_model_tests.blood) requires exhaustive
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

The [pointer model](../../../instantwm/runtime/visibility_model_tests.blood) checks both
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
The [differential tests](../../../instantwm/layout/insertion_targets_tests.blood) compare
ordered targets with the full planner, including a six-leaf case where the
old cache conflated distinct targets under a common ancestor. They compare
the projected slot and fit flag against full layout for all 16 subsets of
four minimum hints, three work areas and five queries including an absent ID.
