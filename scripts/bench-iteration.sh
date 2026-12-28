#!/usr/bin/env bash
# bench-iteration.sh - where does build/test time go in the instantWM Blood port?
#
# Measures wall-clock time (median of $RUNS runs) for the commands an agent runs
# in a loop: `blood check`, `blood build --release`, `blood test --engine vm`
# and `blood test --release --engine native` - both no-op and after editing one
# file. Also attributes the C share by compiling each C host with the flags
# Blood passes to clang, and reports Blood's own --self-profile link stage.
#
# Every scenario runs in one clean snapshot of HEAD (`git archive HEAD`), never
# the working tree, so uncommitted work and stale artifacts cannot skew results.
# "Edit" means appending a comment line, not touch(1): Blood keys on content,
# so a bare touch is a no-op.
#
# Usage:
#   scripts/bench-iteration.sh
#   RUNS=1 VM_TESTS=0 NATIVE_TESTS=0 scripts/bench-iteration.sh
#
# Environment knobs:
#   BLOOD_REPO    checkout to snapshot (default: repo of this script)
#   WORK          scratch directory (default: /tmp/opencode/iter-bench)
#   RUNS          repetitions per scenario (default: 2)
#   VM_TESTS      1 to time `blood test --engine vm` (default: 1)
#   NATIVE_TESTS  1 to time `blood test --release --engine native` (default: 1)
#   BLOOD_CC      C compiler Blood uses for native links (default: clang-19)
#
# Runtime with defaults is roughly 8-10 minutes: the two test lanes execute the
# whole suite and each lane is run once to settle before being timed.

set -uo pipefail

SELF_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BLOOD_REPO=${BLOOD_REPO:-$(cd "$SELF_DIR/.." && pwd)}
WORK=${WORK:-/tmp/opencode/iter-bench}
RUNS=${RUNS:-2}
VM_TESTS=${VM_TESTS:-1}
NATIVE_TESTS=${NATIVE_TESTS:-1}
export BLOOD_CC=${BLOOD_CC:-clang-19}
TIME=/usr/bin/time

LOG=$WORK/logs
SNAP=$WORK/snapshot
PKG=$SNAP/instantwm
TESTCLIENTS=$SNAP/testclients
RESULTS=$LOG/results.tsv

if [ ! -x "$TIME" ]; then
  echo "error: $TIME not found (install the 'time' package)" >&2
  exit 1
fi

mkdir -p "$WORK" "$LOG" || exit 1
: > "$RESULTS"
: > "$LOG/load.txt"

say() { printf '%s\n' "$*"; }
load() { uptime | tee -a "$LOG/load.txt"; }

snapshot() {
  rm -rf "$SNAP"
  mkdir -p "$SNAP"
  git -C "$BLOOD_REPO" archive HEAD | tar -x -C "$SNAP"
}

edit_n=0
edit_blood() { # edit_blood FILE
  edit_n=$((edit_n + 1))
  printf '\n// bench-edit %d\n' "$edit_n" >> "$PKG/$1"
}
edit_c() { # edit_c FILE (test C clients live in the testclients package)
  edit_n=$((edit_n + 1))
  printf '\n/* bench-edit %d */\n' "$edit_n" >> "$TESTCLIENTS/$1"
}
edit_manifest() { # bump the version: a real manifest change, no code change
  edit_n=$((edit_n + 1))
  sed -i "s/version: \"0\.1\.[0-9]*\"/version: \"0.1.$edit_n\"/" "$PKG/package.blood"
}
edit_blood_leaf() { edit_blood ui/paint.blood; }
edit_blood_core() { edit_blood core/types.blood; }
edit_c_x11() { edit_c x11_host_tests.c; }
edit_c_wayland() { # largest Wayland test/client source in testclients c_sources
  local f
  f=$(cd "$TESTCLIENTS" && wc -l wayland_*.c 2>/dev/null | sort -n | tail -2 | head -1 | awk '{print $2}')
  [ -n "$f" ] || f=wayland_host.c
  edit_c "$f"
}

bench() { # bench NAME EDIT-FN COMMAND...
  local name=$1 editfn=$2 i s rc note
  shift 2
  for i in $(seq 1 "$RUNS"); do
    if [ "$editfn" != none ]; then "$editfn"; fi
    "$TIME" -f %e -o "$LOG/$name.$i.time" "$@" > "$LOG/$name.$i.out" 2>&1
    rc=$?
    # /usr/bin/time prepends "Command exited with non-zero status" on failures
    s=$(tail -1 "$LOG/$name.$i.time" 2>/dev/null || echo FAIL)
    note=$(grep -o 'listed=.*' "$LOG/$name.$i.out" | tail -1)
    printf '%s\t%d\t%s\t%d\t%s\n' "$name" "$i" "$s" "$rc" "$note" >> "$RESULTS"
    printf '  %-26s run %d: %ss rc=%d %s\n' "$name" "$i" "$s" "$rc" "$note"
  done
}

median() { sort -n | awk '{a[NR]=$1} END {if (NR==0) print "n/a"; else if (NR%2) printf "%.3f", a[(NR+1)/2]; else printf "%.3f", (a[NR/2]+a[NR/2+1])/2}'; }

summary() {
  {
    echo
    echo "| Scenario | median s | runs | note |"
    echo "|---|---:|---:|---|"
    awk -F'\t' '{print $1}' "$RESULTS" | sort -u | while IFS= read -r name; do
      local med runs note
      med=$(awk -F'\t' -v n="$name" '$1==n && $3!="FAIL" {print $3}' "$RESULTS" | median)
      runs=$(awk -F'\t' -v n="$name" '$1==n' "$RESULTS" | wc -l | tr -d ' ')
      note=$(awk -F'\t' -v n="$name" '$1==n && $5!="" {print $5}' "$RESULTS" | tail -1)
      printf '| %s | %s | %s | %s |\n' "$name" "$med" "$runs" "$note"
    done
  } | tee "$LOG/summary.md"
}

# ---------------------------------------------------------------- setup -----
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

say "== snapshot HEAD -> $SNAP"
snapshot || exit 1
cd "$PKG" || exit 1
load

say "== warm the store once (not timed)"
blood build instantwm.main --release > "$LOG/warm-build.out" 2>&1
blood check > "$LOG/warm-check.out" 2>&1

# ---------------------------------------------------------------- check -----
say "== blood check (no-op / leaf edit / core edit)"
bench check-noop none blood check
bench check-leaf edit_blood_leaf blood check
bench check-core edit_blood_core blood check

# ---------------------------------------------------------------- build -----
say "== blood build instantwm.main --release"
blood build instantwm.main --release > "$LOG/build-settle.out" 2>&1  # absorb check-section edits
bench build-noop none blood build instantwm.main --release
bench build-leaf edit_blood_leaf blood build instantwm.main --release
bench build-core edit_blood_core blood build instantwm.main --release
bench build-c-x11 edit_c_x11 blood build instantwm.main --release
bench build-c-wayland edit_c_wayland blood build instantwm.main --release
bench build-manifest edit_manifest blood build instantwm.main --release

# ---------------------------------------------------------------- vm --------
if [ "$VM_TESTS" = 1 ]; then
  say "== blood test --engine vm (settle, then no-op / leaf edit)"
  ../scripts/test.sh vm > "$LOG/vm-settle.out" 2>&1
  bench vm-noop none ../scripts/test.sh vm
  bench vm-leaf edit_blood_leaf ../scripts/test.sh vm
fi

# ---------------------------------------------------------------- native ----
if [ "$NATIVE_TESTS" = 1 ] && command -v xvfb-run > /dev/null; then
  say "== blood test --release --engine native (under Xvfb)"
  ../scripts/test.sh native > "$LOG/native-settle.out" 2>&1
  bench native-noop none ../scripts/test.sh native
  bench native-leaf edit_blood_leaf ../scripts/test.sh native
  if [ -f backend/x11/x11_backend.blood ]; then
    bench native-single none ../scripts/test.sh native backend/x11/x11_backend.blood
  fi
else
  say "== native tests skipped"
fi

# ---------------------------------------------------------------- C share ---
# Flags Blood passes to clang, captured from the compiler invocations with
# strace; keep in sync with instantwm/package.blood and testclients/package.blood
# (c_flags + include_dirs). Test C sources live in the separate testclients package.
C_FILES=$(python3 - <<'PY'
import re, pathlib
for manifest, prefix in ((pathlib.Path("package.blood"), ""),
                         (pathlib.Path("../testclients/package.blood"), "../testclients/")):
    t = manifest.read_text()
    b = re.search(r"c_sources:\s*\[(.*?)\]", t, re.S).group(1)
    for name in re.findall(r'"([^"]+)"', b):
        print(prefix + name)
PY
)
CFLAGS=(--target=x86_64-unknown-linux-gnu -O3 -std=c11 -Wall -Wextra
  -I/usr/include/freetype2 -I/usr/include/dbus-1.0 -I/usr/lib/dbus-1.0/include
  -I/usr/lib/x86_64-linux-gnu/dbus-1.0/include -I/usr/include/libdrm -I.)

say "== C attribution: clang -O3 -c per host source (median of $RUNS)"
for f in $C_FILES; do
  [ -f "$f" ] || continue
  base=$(basename "$f")
  for i in $(seq 1 "$RUNS"); do
    "$TIME" -f %e -o "$LOG/cc-$base.$i.time" "$BLOOD_CC" "${CFLAGS[@]}" -c "$f" -o "$LOG/cc-${base%.c}.o" > /dev/null 2>&1
  done
  med=$(cat "$LOG/cc-$base".*.time | median)
  lines=$(wc -l < "$f" | tr -d ' ')
  printf '  %-45s %6s lines  %ss\n' "$f" "$lines" "$med"
done

# ---------------------------------------------------------- self-profile ----
# Blood's own stage table: "link" is the final ld.lld link plus any C compile it
# had to redo, "emit" is Blood codegen.
say "== self-profile: link stage on no-op vs after largest wayland_*.c edit"
blood build instantwm.main --release --self-profile > "$LOG/selfprofile-noop.out" 2>&1
grep -E '^(profile:|link|emit|check)' "$LOG/selfprofile-noop.out" | sed 's/^/  no-op: /'
edit_c_wayland
blood build instantwm.main --release --self-profile > "$LOG/selfprofile-wayland.out" 2>&1
grep -E '^(profile:|link|emit|check)' "$LOG/selfprofile-wayland.out" | sed 's/^/  wayland edit: /'

# ---------------------------------------------------------------- report ----
summary
load
say
say "raw logs: $LOG   summary: $LOG/summary.md"
