#!/usr/bin/env bash
# bench-builds.sh - reproducible compilation-time benchmark of the Blood port
# against the Rust original. See "Compilation benchmark" in ../README.md.
#
# Both projects are benchmarked from clean snapshots of their last commit
# (`git archive HEAD`), never from a working tree, so in-progress edits and
# existing build artifacts cannot skew the numbers.
#
# Usage:
#   scripts/bench-builds.sh
#   WORK=/var/tmp/bench RUNS=1 RUST_RELEASE=0 scripts/bench-builds.sh
#
# Environment knobs:
#   BLOOD_REPO      Blood checkout to snapshot (default: repo of this script)
#   RUST_REPO       Rust checkout to snapshot (default: $BLOOD_REPO/../instantWM)
#   WORK            scratch directory (default: ${TMPDIR:-/tmp}/instantwm-bench)
#   RUNS            repetitions of the Blood and Rust incremental scenarios (2)
#   RUST_COLD_RUNS  repetitions of the Rust cold builds, one fresh copy each (1)
#   RUST_BENCH      0 to skip the Rust build timings (default 1; use this when
#                   reusing previously recorded Rust numbers after Blood-only
#                   changes)
#   RUST_RELEASE    1 to include the Rust release build (default 1)
#   BLOOD_CC        C compiler for native links (default: clang-19)
#   CARGO           cargo binary (default: $HOME/.cargo/bin/cargo). The absolute
#                   path bypasses the mise/mbx build-cache wrapper, which evicts
#                   artifacts mid-run and made no-op builds take minutes.
#   CARGO_FLAGS     extra cargo flags (default: --offline; drop it if the pinned
#                   git dependencies have not been fetched into ~/.cargo yet)
#   RELEASE_BUDGET  seconds before the Rust release build is killed (default 1200)
#
# Results are written to $WORK/logs/results.txt (name<TAB>seconds) and every
# raw /usr/bin/time -v log is kept in $WORK/logs/.

set -uo pipefail

SELF_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BLOOD_REPO=${BLOOD_REPO:-$(cd "$SELF_DIR/.." && pwd)}
RUST_REPO=${RUST_REPO:-$BLOOD_REPO/../instantWM}
WORK=${WORK:-${TMPDIR:-/tmp}/instantwm-bench}
RUNS=${RUNS:-2}
RUST_COLD_RUNS=${RUST_COLD_RUNS:-1}
RUST_BENCH=${RUST_BENCH:-1}
RUST_RELEASE=${RUST_RELEASE:-1}
export BLOOD_CC=${BLOOD_CC:-clang-19}
CARGO=${CARGO:-$HOME/.cargo/bin/cargo}
CARGO_FLAGS=${CARGO_FLAGS:---offline}
RELEASE_BUDGET=${RELEASE_BUDGET:-1200}
TIME=/usr/bin/time
LOG=$WORK/logs

if [ ! -x "$TIME" ]; then
  echo "error: $TIME not found (install the 'time' package)" >&2
  exit 1
fi

mkdir -p "$WORK" "$LOG" || exit 1
: > "$LOG/results.txt"
: > "$LOG/load.txt"

say() { printf '%s\n' "$*" | tee -a "$LOG/results.txt" >/dev/null; printf '%s\n' "$*"; }
load() { uptime | tee -a "$LOG/load.txt"; }

to_seconds() {
  awk -F: 'NF==3 {printf "%.2f", $1*3600+$2*60+$3; exit}
           NF==2 {printf "%.2f", $1*60+$2; exit}
           NF==1 {printf "%.2f", $1}' <<< "$1"
}

LAST_RC=0
timed() { # timed NAME DIR COMMAND...
  local name=$1 dir=$2; shift 2
  printf '\n== %s: %s\n' "$name" "$*"
  load
  ( cd "$dir" && "$TIME" -v "$@" ) 2> "$LOG/$name.time"
  LAST_RC=$?
  local elapsed secs
  elapsed=$(awk '/Elapsed \(wall clock\)/ {print $NF}' "$LOG/$name.time")
  secs=$(to_seconds "${elapsed:-0}")
  if [ "$LAST_RC" -ne 0 ]; then
    say "RESULT $name FAIL(rc=$LAST_RC)"
  else
    say "RESULT $name ${secs}s"
  fi
  load
}

snapshot_blood() {
  rm -rf "$WORK/blood"; mkdir -p "$WORK/blood"
  git -C "$BLOOD_REPO" archive HEAD | tar -x -C "$WORK/blood"
}

snapshot_rust() {
  rm -rf "$WORK/rust"; mkdir -p "$WORK/rust"
  git -C "$RUST_REPO" archive HEAD | tar -x -C "$WORK/rust"
}

{
  date
  uname -a
  lscpu | grep -E 'Model name|^CPU\(s\)|Thread|Core|Socket|Hypervisor'
  echo "nproc: $(nproc)"
  free -h | head -2
  echo "blood: $(blood --version 2>&1)"
  echo "clang: $("$BLOOD_CC" --version 2>&1 | head -1)"
  echo "cargo: $("$CARGO" --version 2>&1)"
  echo "rustc: $(rustc --version 2>&1)"
  echo "cargo flags: $CARGO_FLAGS"
} | tee "$LOG/env.txt"

# ---------------------------------------------------------------- Blood -----
for i in $(seq 1 "$RUNS"); do
  snapshot_blood
  PKG=$WORK/blood/instantwm
  rm -rf "$PKG/.blood"
  timed "blood-release-cold-$i" "$PKG" blood build instantwm.main --release
  printf '\n// bench edit\n' >> "$PKG/core/types.blood"
  timed "blood-release-warm-$i" "$PKG" blood build instantwm.main --release
  timed "blood-release-noop-$i" "$PKG" blood build instantwm.main --release

  rm -rf "$PKG/.blood"
  timed "blood-dev-cold-$i" "$PKG" blood build instantwm.main
  printf '\n// bench edit\n' >> "$PKG/core/types.blood"
  timed "blood-dev-warm-$i" "$PKG" blood build instantwm.main
  timed "blood-dev-noop-$i" "$PKG" blood build instantwm.main
done

# ----------------------------------------------------------------- Rust -----
# shellcheck disable=SC2086
if [ "$RUST_BENCH" = 0 ]; then
  say "SKIP rust benchmarks (RUST_BENCH=0)"
  RUST_COLD_RUNS=0
  RUST_RELEASE=0
fi
for i in $(seq 1 "$RUST_COLD_RUNS"); do
  snapshot_rust
  timed "rust-debug-cold-$i" "$WORK/rust" "$CARGO" build $CARGO_FLAGS
  touch "$WORK/rust/src/model.rs"
  timed "rust-debug-warm-$i" "$WORK/rust" "$CARGO" build $CARGO_FLAGS
  timed "rust-debug-noop-$i" "$WORK/rust" "$CARGO" build $CARGO_FLAGS
done

if [ "$RUST_RELEASE" = 1 ]; then
  snapshot_rust
  timed "rust-release-cold" "$WORK/rust" timeout -k 30 "$RELEASE_BUDGET" \
    "$CARGO" build --release $CARGO_FLAGS
  if [ "$LAST_RC" -eq 0 ]; then
    touch "$WORK/rust/src/model.rs"
    timed "rust-release-warm" "$WORK/rust" timeout -k 30 "$RELEASE_BUDGET" \
      "$CARGO" build --release $CARGO_FLAGS
    timed "rust-release-noop" "$WORK/rust" "$CARGO" build --release $CARGO_FLAGS
  else
    say "RESULT rust-release-warm SKIPPED (cold build exceeded ${RELEASE_BUDGET}s or failed)"
  fi
fi

# ------------------------------------------------------- LOC + summary -----
count_loc() { # count_loc DIR EXPR...
  local dir=$1; shift
  [ -d "$dir" ] || { echo n/a; return; }
  find "$dir" "$@" -print0 2>/dev/null | xargs -0 wc -l 2>/dev/null | tail -1
}
LOC_BLOOD=$(count_loc "$WORK/blood/instantwm" -name '*.blood')
LOC_BLOOD_C=$(count_loc "$WORK/blood/instantwm" \( -name '*.c' -o -name '*.h' \))
LOC_RUST=$(count_loc "$WORK/rust/src" -name '*.rs')
say ""
say "Blood .blood: ${LOC_BLOOD:-n/a}"
say "Blood C/h:    ${LOC_BLOOD_C:-n/a}"
say "Rust .rs:     ${LOC_RUST:-n/a}"
say ""
say "All results (name<TAB>seconds):"
cat "$LOG/results.txt"
say ""
say "Raw timing logs: $LOG/"
