#!/usr/bin/env bash
# ffi-profile.sh - category counts for shared-library FFI, generated host-field
# accessors, file syscalls via strace, and hardware counters via perf.
#
# Builds instantwm.ffi_workload.main with -DWM_FFI_COUNT, preloads
# scripts/ffi-count.c, and runs the bar, x11, cursor and GPU workloads (x11
# is skipped cleanly when no display is available; GPU passes enforce their
# cursor damage/transfer/draw budgets). Results are printed and written to
# WORK/report.
#
# Usage:
#   scripts/ffi-profile.sh                 # print report
#   scripts/ffi-profile.sh --save FILE      # also write numeric baseline TSV
#   scripts/ffi-profile.sh --check FILE     # fail if any metric grows >0%
#
# Environment: WORK (default /tmp/opencode/ffi-profile), FFI_TOLERANCE_PCT (0),
# FFI_SKIP_STRACE, FFI_SKIP_PERF, BLOOD_REAL_CC.

set -uo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
WORK=${WORK:-/tmp/opencode/ffi-profile}
TOL=${FFI_TOLERANCE_PCT:-0}
SAVE=""
CHECK=""
while (($#)); do
    case "$1" in
        --save) SAVE=${2:-}; shift 2 ;;
        --check) CHECK=${2:-}; shift 2 ;;
        -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

mkdir -p "$WORK" "$WORK/runtime"
chmod 700 "$WORK/runtime"
export XDG_RUNTIME_DIR="$WORK/runtime"
rm -f "$WORK"/*.cats "$WORK"/*.log "$WORK"/*.strace "$WORK"/*.perf "$WORK/report"

CC=${CC:-cc}
SHIM="$WORK/ffi-count.so"
BIN="$WORK/ffi_workload"
$CC -shared -fPIC -O2 -I/usr/include/freetype2 -o "$SHIM" "$ROOT/scripts/ffi-count.c" -ldl || exit 1

echo "== build ffi_workload (-DWM_FFI_COUNT)"
(
    cd "$ROOT/instantwm" || exit 1
    BLOOD_CC="$ROOT/scripts/ffi-cc.sh" INSTANTWM_REAL_CC="${BLOOD_REAL_CC:-clang}" \
        BLOOD_OBJ_CACHE=0 blood build instantwm.ffi_workload.main --release -o "$BIN"
) || exit 1

run_with_display() {
    if command -v xvfb-run >/dev/null 2>&1; then
        xvfb-run -a -s "-screen 0 1280x800x24" "$@"
    else
        "$@"
    fi
}

REPORT_TSV="$WORK/metrics.tsv"
: > "$REPORT_TSV"

run_mode() {
    local mode=$1
    local cats="$WORK/$mode.cats"
    local log="$WORK/$mode.log"
    echo "== workload: $mode"
    run_with_display env LD_PRELOAD="$SHIM" FFI_COUNT_OUT="$cats" "$BIN" "$mode" >"$log" 2>&1
    local rc=$?
    if [ $rc -ne 0 ]; then
        echo "   FAILED rc=$rc (see $log)"
        sed -n '1,20p' "$log"
    fi
    if [[ $mode == gpu* ]]; then
        if ((rc)) || [[ ! -s $cats ]] || ! grep -q '^# gpu damage_pixels=[0-9]\+$' "$log"; then
            echo "Missing GPU measurements" >&2
            exit 1
        fi
        awk -F= -v mode="$mode" '/^# gpu / {printf "gpu\t%s\tdamage_pixels\t%s\n", mode, $2}' "$log" >> "$REPORT_TSV"
    fi
    if [ -f "$cats" ]; then
        awk -v mode="$mode" '
            $1 == "gpu" { printf "gpu\t%s\t%s\t%s\n", mode, $2, $3 }
            $1 == "category" { printf "ffi\t%s\t%s\t%s\n", mode, $2, $3; cats[$2] = $3 }
            $1 == "symbol" { printf "ffi_symbol\t%s\t%s.%s\t%s\n", mode, $2, $3, $4 }
        ' "$cats" >> "$REPORT_TSV"
    fi
    grep -E '^# ffi_(fields|skip)' "$log" | while IFS= read -r line; do
        printf '   %s\n' "$line"
        case "$line" in
            "# ffi_fields "*)
                label=$(printf '%s' "$line" | awk '{print $3}')
                for kv in $(printf '%s' "$line" | awk '{for(i=4;i<=NF;i++) print $i}'); do
                    key=${kv%%=*}; val=${kv#*=}
                    printf 'field\t%s\t%s\t%s\n' "$label" "$key" "$val" >> "$REPORT_TSV"
                done
                ;;
        esac
    done
    if [ -f "$cats" ]; then
        printf '   shared-library calls:'
        awk '$1 == "category" { printf " %s=%s", $2, $3 } END { print "" }' "$cats"
        printf '   top symbols:'
        awk '$1 == "symbol" && $4 + 0 > 0 { print $4, $2 "." $3 }' "$cats" | sort -k1,1nr | head -8 | awk '{ printf " %s=%s", $2, $1 } END { print "" }'
    fi

    if [ -z "${FFI_SKIP_STRACE:-}" ] && command -v strace >/dev/null 2>&1; then
        local st="$WORK/$mode.strace"
        run_with_display strace -f -c -e trace=%file,read,write -o "$st" "$BIN" "$mode" >/dev/null 2>&1 || true
        if [ -f "$st" ]; then
            echo "   strace (file/read/write):"
            awk '
                $1 ~ /^[0-9.]+$/ && $NF != "total" && $NF != "syscall" && NF >= 5 {
                    calls = (NF >= 6) ? $(NF-2) : $(NF-1)
                    printf "%s %s\n", calls, $NF
                }
            ' "$st" | sort -k1,1nr | head -8 | while read -r calls sys; do
                printf '     %s=%s\n' "$sys" "$calls"
            done
            awk '
                $1 ~ /^[0-9.]+$/ && $NF != "total" && $NF != "syscall" && NF >= 5 {
                    calls = (NF >= 6) ? $(NF-2) : $(NF-1)
                    printf "strace\t%s\t%s\t%s\n", "'"$mode"'", $NF, calls
                }
            ' "$st" >> "$REPORT_TSV"
        fi
    fi

    if [ -z "${FFI_SKIP_PERF:-}" ] && command -v perf >/dev/null 2>&1; then
        local pf="$WORK/$mode.perf"
        run_with_display perf stat -x, -e cycles,instructions,branches,branch-misses,cache-misses -o "$pf" -- "$BIN" "$mode" >/dev/null 2>&1 || true
        if [ -f "$pf" ]; then
            echo "   perf:"
            awk -F, '$1 ~ /^[0-9]+$/ && $3 ~ /:/ {
                printf "     %s=%s\n", $3, $1
            }' "$pf"
            awk -F, '$1 ~ /^[0-9]+$/ && $3 ~ /:/ {
                printf "perf\t%s\t%s\t%s\n", "'"$mode"'", $3, $1
            }' "$pf" >> "$REPORT_TSV"
        fi
    fi
}

for mode in bar_setup bar x11_setup x11 cursor_setup cursor gpu_setup gpu gpu_retained_setup gpu_retained; do
    run_mode "$mode"
done

# Add setup-subtracted deltas so the counts describe the operation loop, not
# process startup, host open, EGL initialization, or initial font loading.
awk -F'\t' '
    FNR == NR {
        if ($2 ~ /_setup$/) {
            m = $2
            sub(/_setup$/, "", m)
            base[$1 "\t" m "\t" $3] = $4
        }
        next
    }
    {
        if ($2 ~ /_setup$/) next
        key = $1 "\t" $2 "\t" $3
        if (key in base) {
            d = $4 - base[key]
            if (d > 0 || $1 == "gpu") printf "%s_delta\t%s\t%s\t%s\n", $1, $2, $3, d
        }
    }
' "$REPORT_TSV" "$REPORT_TSV" > "$WORK/delta.tsv"
cat "$WORK/delta.tsv" >> "$REPORT_TSV"

echo "== operation deltas (loop only, setup subtracted)"
awk -F'\t' '$1 == "ffi_delta" || $1 == "field_delta" || $1 == "strace_delta" {
    printf "   %s %s %s=%s\n", $2, $1, $3, $4
}' "$WORK/delta.tsv" | sort -k1,1 -k4,4nr | head -40

cp "$REPORT_TSV" "$WORK/report"
for scene in gpu gpu_retained; do
awk -F'\t' -v scene="$scene" '
    function bad(message) {
        printf "GPU cursor budget failed (%s): %s\n", scene, message
        failed = 1
    }
    $2 == scene && $1 == "gpu_delta" { print scene, $3, $4; metric[$3]=$4 }
    $2 == scene && $1 == "ffi_symbol_delta" { print scene, $3, $4; calls[$3]=$4 }
    END {
        if (metric["damage_pixels"] < 24 || metric["damage_pixels"] > 24*128*128)
            bad("damage_pixels=" metric["damage_pixels"])
        if (metric["upload_bytes"]) bad("upload_bytes=" metric["upload_bytes"])
        if (metric["readback_bytes"]) bad("readback_bytes=" metric["readback_bytes"])
        if (calls["gl.glFinish"]) bad("glFinish=" calls["gl.glFinish"])
        if (calls["gl.glGenTextures"]) bad("glGenTextures=" calls["gl.glGenTextures"])
        if (calls["gl.glDeleteTextures"]) bad("glDeleteTextures=" calls["gl.glDeleteTextures"])
        if (calls["gl.glDrawArrays"] > (scene == "gpu" ? 24 : 48))
            bad("glDrawArrays=" calls["gl.glDrawArrays"])
        if (failed) exit 1
    }
' "$WORK/delta.tsv" || exit 1
done

if [ -n "$SAVE" ]; then
    cp "$REPORT_TSV" "$SAVE"
    echo "== saved baseline: $SAVE"
fi

if [ -n "$CHECK" ]; then
    if [ ! -f "$CHECK" ]; then
        echo "error: baseline $CHECK not found" >&2
        exit 1
    fi
    echo "== compare against $CHECK (tolerance ${TOL}%)"
    awk -F'\t' -v tol="$TOL" '
        FNR == NR { base[$1 "\t" $2 "\t" $3] = $4; next }
        {
            if ($1 !~ /_delta$/ || $1 ~ /^perf/) next
            k = $1 "\t" $2 "\t" $3
            if (!(k in base)) {
                if ($4 + 0 > 0) {
                    printf "REGRESSION %s: new %s\n", k, $4
                    bad = 1
                }
                next
            }
            b = base[k]; c = $4
            if (b + 0 == 0) {
                if (c + 0 > 0) { printf "REGRESSION %s: 0 -> %s\n", k, c; bad = 1 }
            } else {
                delta = (c - b) * 100.0 / b
                if (delta > tol) { printf "REGRESSION %s: %s -> %s (%+.1f%%)\n", k, b, c, delta; bad = 1 }
            }
        }
        END { exit bad ? 1 : 0 }
    ' "$CHECK" "$REPORT_TSV"
    if [ $? -ne 0 ]; then
        echo "RESULT: FAILED"
        exit 1
    fi
    echo "RESULT: OK"
fi
