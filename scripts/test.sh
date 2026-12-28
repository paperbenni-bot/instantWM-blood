#!/usr/bin/env bash
# Keep Blood's user cache warm, but give tests their own desktop.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd -P)
cd "$root"
mode=${1:-vm}
if (($#)); then shift; fi
engine=(--release --engine native)
case "$mode" in
    vm) engine=(--engine vm); selection=(--skip-tag integration --skip-tag native) ;;
    native|nested) selection=(--skip-tag vm) ;;
    integration) selection=(--tag integration) ;;
    *) echo "usage: scripts/test.sh [vm|native|integration|nested] [blood test options]" >&2; exit 2 ;;
esac
for arg in "$@"; do
    case "$arg" in
        --list) engine=() ;;
        --db|--db=*|--engine|--engine=*) echo 'Use BLOOD_DB and the runner mode' >&2; exit 2 ;;
    esac
done
scripts/check_test_boundaries.py >&2
blood=$(realpath "$(command -v blood)")
cache=$(realpath -m "${XDG_CACHE_HOME:-$HOME/.cache}/blood")
mkdir -p "$cache"
chmod go-w "$cache"
db_mount=()
db_args=()
if [[ -n ${BLOOD_DB:-} ]]; then
    db=$(realpath -m "$BLOOD_DB")
    mkdir -p "$db/k2-cache"
    printf '%s' "$root" > "$db/k2-cache/checkout-root.main"
    db_mount=(--bind "$db" "$db")
    db_args=(--db "$db")
fi
cc=${BLOOD_CC:-clang-19}
if ! command -v "$cc" >/dev/null && [[ -z ${BLOOD_CC:-} ]]; then cc=clang; fi
command -v "$cc" >/dev/null
# No inherited sockets, credentials, display names, host /tmp, devices or
# abstract Unix sockets. Never fall back to a live desktop on setup failure.
mounts=(--ro-bind /usr /usr --ro-bind /etc /etc --dev /dev --proc /proc
        --tmpfs /tmp --dir /tmp/.X11-unix --chmod 1777 /tmp --chmod 1777 /tmp/.X11-unix
        --tmpfs /run --dir /run/test --dir /var/tmp)
for dir in /bin /sbin /lib /lib64; do
    if [[ -L $dir ]]; then mounts+=(--symlink "$(readlink "$dir")" "$dir")
    elif [[ -d $dir ]]; then mounts+=(--ro-bind "$dir" "$dir"); fi
done
if [[ $blood != /usr/* ]]; then
    toolchain=$(dirname "$blood")
    if [[ -d $toolchain/std-store ]]; then
        mounts+=(--ro-bind "$toolchain" "$toolchain")
    else
        mounts+=(--ro-bind "$blood" "$blood")
    fi
fi
# Allow individual X11 test clients from a local tool installation without
# exposing the rest of the caller's PATH or home to the sandbox.
if [[ $mode != vm ]]; then
    for client in xev xterm xmessage xdotool; do
        if binary=$(command -v "$client"); then
            mounts+=(--ro-bind "$(realpath "$binary")" "/test-bin/$client")
        else
            echo "Missing X11 test client: $client" >&2
        fi
    done
fi
if [[ -d /var/cache/fontconfig ]]; then mounts+=(--ro-bind /var/cache/fontconfig /var/cache/fontconfig); fi
exec bwrap --die-with-parent --new-session --unshare-all --clearenv \
    "${mounts[@]}" --ro-bind "$root" "$root" "${db_mount[@]}" \
    --bind "$cache" "$HOME/.cache/blood" --chdir "$root/instantwm" \
    --setenv HOME "$HOME" --setenv PATH /test-bin:/usr/local/bin:/usr/bin:/bin \
    --setenv INSTANTWM_STRICT_PERF "${INSTANTWM_STRICT_PERF:-0}" \
    --setenv XDG_RUNTIME_DIR /run/test --setenv LANG C.UTF-8 \
    --setenv BLOOD_CC "$cc" --setenv BLOOD_JOBS 1 \
    --setenv BLOOD_NO_VERDICT_CACHE "${BLOOD_NO_VERDICT_CACHE:-0}" \
    /bin/bash -ec '
        chmod 700 "$XDG_RUNTIME_DIR"
        mkdir -p "$HOME/.config" "$HOME/.local/share"
        mode=$1
        shift
        if [[ $mode == vm ]]; then exec "$@"; fi
        if [[ $mode == nested ]] && command -v weston >/dev/null; then
            weston --backend=headless --socket=bench-weston --idle-time=0 \
                --width=1280 --height=800 >/tmp/weston.log 2>&1 &
            for attempt in {1..100}; do
                [[ ! -S $XDG_RUNTIME_DIR/bench-weston ]] || break
                sleep .05
            done
            [[ -S $XDG_RUNTIME_DIR/bench-weston ]] || { cat /tmp/weston.log >&2; exit 1; }
            export WAYLAND_DISPLAY=bench-weston
        fi
        exec dbus-run-session --config-file=../scripts/test-bus.conf -- ../scripts/with_test_x11.sh "$@"
    ' test "$mode" "$blood" test "${db_args[@]}" "${engine[@]}" "${selection[@]}" "$@"
