#!/usr/bin/env bash
# bench-runtime.sh - runtime performance harness and regression gate.
#
# Runs three layers over a clean snapshot of the repo:
#   1. `blood bench` microbenchmarks over the hot pure core (layout, tags,
#      focus, bar, IPC),
#   2. the event-loop throughput tests (FakeBackend effect service) which
#      report ns/event and heap allocations,
#   3. backend round-trip counts against real Xvfb (X11) and, when weston is
#      available, a nested Wayland compositor.
#
# Results are written to docs/RUNTIME-PERF.md (between the PERF markers; the
# Interpretation section outside them is preserved). With BENCH_BASE=<file>
# the run is compared against a previous RUNTIME-PERF.md and the script exits
# non-zero when any benchmark regressed by more than BENCH_TOLERANCE_PCT.
# Round-trip counts are additionally gated on ROUNDTRIP_BUDGET.
#
# Usage:
#   scripts/bench-runtime.sh
#   BENCH_BASE=docs/RUNTIME-PERF.base.md scripts/bench-runtime.sh
#
# Environment knobs:
#   BLOOD_REPO       checkout to snapshot (default: repo of this script)
#   WORK             scratch directory (default: /tmp/opencode/runtime-bench)
#   OUT              document to update (default: <repo>/docs/RUNTIME-PERF.md)
#   BENCH_BASE       previous RUNTIME-PERF.md to diff against (optional)
#   BENCH_TOLERANCE_PCT  allowed slowdown per benchmark (default: 20)
#   ROUNDTRIP_BUDGET     max round trips for any single operation (default: 120)
#   BENCH_SAMPLES    samples per fast benchmark (default: 15)
#   HEAVY_SAMPLES    samples for the 64-window insertion benches (default: 3)
#   EVENTS          1 to run the event-loop tests (default: 1)
#   ROUNDTRIPS      1 to run the backend round-trip tests (default: 1)
#   X11_ROUNDTRIPS  1 to run the X11/Xvfb round trips (default: 1)
#   WAYLAND_ROUNDTRIPS 1 to run the Wayland round trips (default: 1)
#   BLOOD_CC         C compiler for native test links (default: clang-19)
#
# The snapshot is `git archive HEAD` plus an overlay of this harness's own
# (uncommitted) files, so other agents' working-tree edits cannot skew the
# numbers and the bench files do not need to be committed first.

set -uo pipefail

SELF_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BLOOD_REPO=${BLOOD_REPO:-$(cd "$SELF_DIR/.." && pwd)}
WORK=${WORK:-/tmp/opencode/runtime-bench}
OUT=${OUT:-$BLOOD_REPO/docs/RUNTIME-PERF.md}
BENCH_BASE=${BENCH_BASE:-}
BENCH_TOLERANCE_PCT=${BENCH_TOLERANCE_PCT:-20}
ROUNDTRIP_BUDGET=${ROUNDTRIP_BUDGET:-120}
BENCH_SAMPLES=${BENCH_SAMPLES:-15}
HEAVY_SAMPLES=${HEAVY_SAMPLES:-3}
EVENTS=${EVENTS:-1}
ROUNDTRIPS=${ROUNDTRIPS:-1}
X11_ROUNDTRIPS=${X11_ROUNDTRIPS:-1}
WAYLAND_ROUNDTRIPS=${WAYLAND_ROUNDTRIPS:-1}
export BLOOD_CC=${BLOOD_CC:-clang-19}
export BLOOD_NO_VERDICT_CACHE=${BLOOD_NO_VERDICT_CACHE:-1}

SNAP=$WORK/snapshot
LOG=$WORK/logs
PKG=$SNAP/instantwm
DATA=$LOG/data.tsv
STATUS=0

# Files this harness owns; overlaid onto the HEAD snapshot because they are
# (mostly) uncommitted while several agents share the tree.
OVERLAY=(
  "instantwm/bench"
  "instantwm/x11_host.h"
  "instantwm/x11_core.c"
  "instantwm/backend/x11.blood"
  "instantwm/wayland_host.h"
  "instantwm/wayland_core.c"
  "instantwm/backend/wayland.blood"
)

say() { printf '%s\n' "$*"; }
load() { uptime; }

snapshot() {
  rm -rf "$SNAP"
  mkdir -p "$SNAP"
  git -C "$BLOOD_REPO" archive HEAD | tar -x -C "$SNAP" || return 1
  local f
  for f in "${OVERLAY[@]}"; do
    if [ -e "$BLOOD_REPO/$f" ]; then
      mkdir -p "$SNAP/$(dirname "$f")"
      cp -a "$BLOOD_REPO/$f" "$SNAP/$f" || return 1
    fi
  done
  # Keep the harness's own script visible inside the snapshot for reference.
  mkdir -p "$SNAP/scripts"
  cp -a "$SELF_DIR/bench-runtime.sh" "$SNAP/scripts/bench-runtime.sh"
}

record() { printf '%s\n' "$*" >> "$DATA"; }

# ---------------------------------------------------------------- benches ---
run_bench() { # run_bench OUTNAME ARGS...
  local name=$1
  shift
  say "== blood bench: $name"
  ( cd "$PKG" && blood bench "$@" ) > "$LOG/$name.out" 2>&1
  local rc=$?
  if [ $rc -ne 0 ]; then
    say "   FAILED (rc=$rc), see $LOG/$name.out"
    STATUS=1
    return
  fi
  awk '$1 ~ /^instantwm\.bench_/ { printf "bench\t%s\t%s\t%s\n", $1, $2, $3 }' "$LOG/$name.out" >> "$DATA"
  grep -E '^instantwm\.bench_' "$LOG/$name.out" | sed 's/^/   /'
}

# ----------------------------------------------------------- event loop ----
run_events() {
  say "== event-loop throughput (FakeBackend, native tests)"
  ( cd "$PKG" && blood test --release --engine native --show-output -k events bench/events_bench_tests.blood ) \
    > "$LOG/events.out" 2>&1
  if [ $? -ne 0 ]; then
    say "   FAILED, see $LOG/events.out"
    STATUS=1
    return
  fi
  grep -oE '^# bench events_[a-z_]+: ns_per_event=[0-9]+ allocs_per_1000=[0-9]+' "$LOG/events.out" |
  while IFS= read -r line; do
    label=$(printf '%s' "$line" | sed -E 's/^# bench events_([a-z_]+):.*/\1/')
    ns=$(printf '%s' "$line" | sed -E 's/.*ns_per_event=([0-9]+).*/\1/')
    al=$(printf '%s' "$line" | sed -E 's/.*allocs_per_1000=([0-9]+).*/\1/')
    printf 'events\t%s\t%s\t%s\n' "$label" "$ns" "$al" >> "$DATA"
    say "   events_$label: ns/event=$ns allocs/1000=$al"
  done
}

# ----------------------------------------------------------- round trips ----
run_roundtrip_block() { # run_roundtrip_block LOGNAME CMD...
  local name=$1
  shift
  say "== round trips: $name"
  "$@" > "$LOG/$name.out" 2>&1
  if [ $? -ne 0 ]; then
    say "   FAILED, see $LOG/$name.out"
    STATUS=1
    return
  fi
  while IFS= read -r line; do
    label=$(printf '%s' "$line" | sed -E 's/^# roundtrip ([a-z0-9_]+):.*/\1/')
    rest=${line#*: }
    if printf '%s' "$rest" | grep -q '='; then
      for kv in $rest; do
        key=${kv%%=*}
        val=${kv#*=}
        printf 'roundtrip\t%s\t%s\t%s\n' "$label" "$key" "$val" >> "$DATA"
        say "   ${label}.${key}: $val"
        if [ "$val" -gt "$ROUNDTRIP_BUDGET" ]; then
          say "   BUDGET EXCEEDED: ${label}.${key}=$val > $ROUNDTRIP_BUDGET"
          STATUS=1
        fi
      done
    else
      printf 'roundtrip\t%s\tcount\t%s\n' "$label" "$rest" >> "$DATA"
      say "   ${label}.count: $rest"
      if [ "$rest" -gt "$ROUNDTRIP_BUDGET" ]; then
        say "   BUDGET EXCEEDED: ${label}.count=$rest > $ROUNDTRIP_BUDGET"
        STATUS=1
      fi
    fi
  done < <(grep -oE '^# roundtrip [a-z0-9_]+: .*' "$LOG/$name.out")
}

run_x11_roundtrips() {
  if ! command -v xvfb-run > /dev/null; then
    say "== X11 round trips skipped (no xvfb-run)"
    return
  fi
  run_roundtrip_block x11_roundtrips \
    xvfb-run -a -s "-screen 0 1280x800x24" \
    bash -c "cd '$PKG' && blood test --release --engine native --show-output -k roundtrip bench/x11_roundtrip_tests.blood"
}

run_wayland_roundtrips() {
  if [ ! -f "$PKG/bench/wayland_roundtrip_tests.blood" ]; then return; fi
  local runtime_dir=${XDG_RUNTIME_DIR:-$WORK/xdg-runtime}
  mkdir -p "$runtime_dir"
  chmod 700 "$runtime_dir"
  local weston_pid=""
  if command -v weston > /dev/null; then
    # A throwaway headless parent compositor so the nested Wayland path (and
    # its parent-side round trips) is measured for real.
    ( XDG_RUNTIME_DIR=$runtime_dir weston --backend=headless-backend.so \
        --socket=bench-weston --idle-time=0 --width=1280 --height=800 \
        > "$LOG/weston.out" 2>&1 & echo $! > "$LOG/weston.pid" )
    sleep 2
    weston_pid=$(cat "$LOG/weston.pid" 2>/dev/null || true)
  fi
  local wayland_display=""
  [ -n "$weston_pid" ] && wayland_display="bench-weston"
  run_roundtrip_block wayland_roundtrips \
    env XDG_RUNTIME_DIR="$runtime_dir" WAYLAND_DISPLAY="${wayland_display:-${WAYLAND_DISPLAY:-}}" \
    bash -c "cd '$PKG' && blood test --release --engine native --show-output -k roundtrip bench/wayland_roundtrip_tests.blood"
  if [ -n "$weston_pid" ]; then
    kill "$weston_pid" 2> /dev/null
    wait "$weston_pid" 2> /dev/null
  fi
}

# ---------------------------------------------------------------- report ----
machine_block() {
  echo "| | |"
  echo "|---|---|"
  echo "| CPU | $(lscpu | grep -m1 'Model name' | sed 's/^[^:]*: *//') ($(nproc) vCPUs) |"
  echo "| Memory | $(free -h | awk '/^Mem:/ {print $2}') |"
  echo "| OS | $(. /etc/os-release 2>/dev/null && echo "$PRETTY_NAME") $(uname -r) |"
  echo "| Blood | $(blood --version 2>&1) |"
  echo "| C compiler | $("${BLOOD_CC}" --version 2>&1 | head -1) |"
  echo "| Linker | $(ld.lld --version 2>&1 | head -1) |"
  echo "| Date | $(date -u '+%Y-%m-%d %H:%M UTC') |"
  echo "| Snapshot | HEAD $(git -C "$BLOOD_REPO" rev-parse --short HEAD) + bench overlay |"
}

table_bench() {
  echo "| Benchmark | ns/op (median) | p95 ns/op |"
  echo "|---|---:|---:|"
  awk -F'\t' '$1=="bench" { printf "| %s | %s | %s |\n", $2, $3, $4 }' "$DATA"
}

table_events() {
  echo "| Event stream | ns/event | allocs / 1000 events |"
  echo "|---|---:|---:|"
  awk -F'\t' '$1=="events" { printf "| events_%s | %s | %s |\n", $2, $3, $4 }' "$DATA"
}

table_roundtrips() {
  echo "| Operation | Metric | Round trips | Budget |"
  echo "|---|---|---:|---:|"
  awk -F'\t' -v budget="$ROUNDTRIP_BUDGET" '$1=="roundtrip" { printf "| %s | %s | %s | %s |\n", $2, $3, $4, budget }' "$DATA"
}

generate_section() {
  {
    echo "<!-- PERF:BEGIN (generated by scripts/bench-runtime.sh; do not edit this block by hand) -->"
    echo
    echo "_Generated $(date -u '+%Y-%m-%d %H:%M UTC') from a clean snapshot of HEAD $(git -C "$BLOOD_REPO" rev-parse --short HEAD) plus the harness overlay._"
    echo
    echo "## Machine and toolchain"
    echo
    machine_block
    echo
    echo "## Microbenchmarks (\`blood bench\`, median ns/op)"
    echo
    table_bench
    echo
    echo "## Event-loop throughput (FakeBackend effect service)"
    echo
    table_events
    echo
    echo "## Backend round trips (Xvfb X11 / nested Wayland)"
    echo
    table_roundtrips
    echo
    echo "<!-- DATA:BEGIN (machine-readable baseline for BENCH_BASE) -->"
    echo '```'
    cat "$DATA"
    echo '```'
    echo "<!-- DATA:END -->"
    echo "<!-- PERF:END -->"
  }
}

write_doc() {
  local section=$1
  mkdir -p "$(dirname "$OUT")"
  if [ -f "$OUT" ] && grep -q '<!-- PERF:BEGIN' "$OUT"; then
    awk -v sec="$section" '
      BEGIN { while ((getline line < sec) > 0) secbuf = secbuf line "\n" }
      /<!-- PERF:BEGIN/ { printf "%s", secbuf; inblock=1; next }
      /<!-- PERF:END/ { inblock=0; next }
      !inblock { print }
    ' "$OUT" > "$OUT.tmp" && mv "$OUT.tmp" "$OUT"
  else
    {
      echo "# Runtime performance: instantWM Blood port"
      echo
      echo "Generated by [\`scripts/bench-runtime.sh\`](../scripts/bench-runtime.sh)."
      echo "Run it from the repo root; it snapshots HEAD, overlays the harness files,"
      echo "builds in the shared Blood store and rewrites the generated block below."
      echo
      cat "$section"
      echo
      echo "## Interpretation"
      echo
      echo "See the notes in this section after the first run."
    } > "$OUT"
  fi
}

# ------------------------------------------------------------- compare -----
compare_base() {
  [ -n "$BENCH_BASE" ] || return 0
  if [ ! -f "$BENCH_BASE" ]; then
    say "error: BENCH_BASE '$BENCH_BASE' not found"
    STATUS=1
    return
  fi
  say "== compare against $BENCH_BASE (tolerance ${BENCH_TOLERANCE_PCT}%)"
  sed -n '/<!-- DATA:BEGIN/,/<!-- DATA:END/p' "$BENCH_BASE" | grep -v '<!--' | grep -v '```' > "$LOG/base.tsv"
  awk -F'\t' -v tol="$BENCH_TOLERANCE_PCT" '
    function cmp(key, cur) {
      if (key in base && base[key] > 0) {
        delta = (cur - base[key]) * 100.0 / base[key]
        if (delta > tol) {
          printf "REGRESSION %s: %s -> %s (%+.1f%%)\n", key, base[key], cur, delta
          bad = 1
        }
      }
    }
    FNR==NR {
      if ($1=="bench") base["bench/" $2]=$3
      else if ($1=="events") { base["events/" $2 "/ns"]=$3; base["events/" $2 "/alloc"]=$4 }
      else if ($1=="roundtrip") base["rt/" $2 "/" $3]=$4
      next
    }
    $1=="bench" { cmp("bench/" $2, $3) }
    $1=="events" { cmp("events/" $2 "/ns", $3); cmp("events/" $2 "/alloc", $4) }
    $1=="roundtrip" { cmp("rt/" $2 "/" $3, $4) }
    END { exit bad ? 1 : 0 }
  ' "$LOG/base.tsv" "$DATA"
  if [ $? -ne 0 ]; then
    say "   regression gate FAILED"
    STATUS=1
  else
    say "   no benchmark regressed more than ${BENCH_TOLERANCE_PCT}%"
  fi
}

# ----------------------------------------------------------------- main -----
mkdir -p "$WORK" "$LOG" || exit 1
: > "$DATA"

{
  date
  uname -a
  lscpu | grep -E 'Model name|^CPU\(s\)|Thread|Core|Socket|Hypervisor'
  echo "nproc: $(nproc)"
  free -h | head -2
  echo "blood: $(blood --version 2>&1)"
  echo "clang: $("$BLOOD_CC" --version 2>&1 | head -1)"
  echo "linker: $(ld.lld --version 2>&1 | head -1)"
} | tee "$LOG/env.txt"

say "== snapshot HEAD -> $SNAP (overlay: ${#OVERLAY[@]} paths)"
snapshot || { say "snapshot failed"; exit 1; }
load

say "== warm the store once (not timed)"
( cd "$PKG" && blood build instantwm.main --release ) > "$LOG/warm-build.out" 2>&1
( cd "$PKG" && blood check ) > "$LOG/warm-check.out" 2>&1

# Layout: the 64-window insertion benches are pathologically expensive (one
# enumeration takes seconds), so they get their own cheap-sampling group.
run_bench layout_fast --samples "$BENCH_SAMPLES" bench/layout_bench.blood
run_bench layout_heavy --samples "$HEAVY_SAMPLES" --warmup-ms 1 --min-ms 1 bench/layout_heavy_bench.blood
run_bench tags_focus_bar_ipc --samples "$BENCH_SAMPLES" \
  bench/tags_bench.blood bench/focus_bench.blood bench/bar_bench.blood bench/ipc_bench.blood

if [ "$EVENTS" = 1 ]; then
  run_events
fi
if [ "$ROUNDTRIPS" = 1 ]; then
  if [ "$X11_ROUNDTRIPS" = 1 ]; then run_x11_roundtrips; fi
  if [ "$WAYLAND_ROUNDTRIPS" = 1 ]; then run_wayland_roundtrips; fi
fi

compare_base

say "== write $OUT"
generate_section > "$WORK/generated.md"
write_doc "$WORK/generated.md"

say
say "raw logs: $LOG"
if [ $STATUS -ne 0 ]; then
  say "RESULT: FAILED (see above)"
else
  say "RESULT: OK"
fi
exit $STATUS
