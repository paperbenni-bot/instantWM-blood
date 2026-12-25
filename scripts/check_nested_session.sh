#!/usr/bin/env bash
# Exercise both release entry points against a private headless Weston.
set -euo pipefail
cd "$(dirname "$0")/.."
root=$(mktemp -d)
export HOME=$root XDG_RUNTIME_DIR=$root XDG_CONFIG_HOME=$root/config INSTANTWM_AUTOSTART=0
export INSTANTWM_SOCKET=$root/wm.sock INSTANTWM_SOCKET_BIND=$root/wm.sock
unset DISPLAY WAYLAND_DISPLAY
mkdir -p "$XDG_CONFIG_HOME"
cleanup() {
    local status=$?
    if [[ -n ${wm:-} ]]; then kill "$wm" 2>/dev/null || true; fi
    if [[ -n ${parent:-} ]]; then kill "$parent" 2>/dev/null || true; fi
    if (( status )); then cat "$root"/*.log >&2; fi
    rm -rf "$root"
}
trap cleanup EXIT
wait_socket() {
    for index in {1..100}; do
        if [[ -S $1 ]]; then return 0; fi
        sleep .05
    done
    echo "Missing socket $1" >&2
    return 1
}
for scale in 1 2; do
    weston --backend=headless --renderer=pixman --shell=kiosk-shell.so \
        --width=1200 --height=800 --scale="$scale" --socket=qa-parent --idle-time=0 \
        >"$root/parent.log" 2>&1 &
    parent=$!
    wait_socket "$root/qa-parent"
    WAYLAND_DISPLAY=qa-parent instantwm/instantwm --backend nested >"$root/wm.log" 2>&1 &
    wm=$!
    wait_socket "$INSTANTWM_SOCKET"
    timeout 5 ctl/ctl status >/dev/null
    timeout 5 ctl/ctl --json monitor list | python3 -c '
import json, sys
scale = int(sys.argv[1])
monitor, = json.load(sys.stdin)["MonitorList"]["0"]
size = monitor["width"], monitor["height"]
assert size == (1200 // scale, 800 // scale), size
print(f"Weston scale {scale} reported {size}")
' "$scale"
    kill "$parent"
    wait "$parent" || true
    parent=
    timeout 5 tail --pid="$wm" -f /dev/null
    wait "$wm"
    wm=
    test ! -S "$INSTANTWM_SOCKET"
done
