#!/usr/bin/env bash
# Switch real RandR modes while the WM is running on an isolated server.
set -euo pipefail
cd "$(dirname "$0")/.."
if [[ ${1:-} != --inside-xvfb ]]; then
    exec scripts/with_test_bus.sh scripts/with_test_x11.sh bash scripts/check_randr_resize.sh --inside-xvfb
fi
root=$(mktemp -d)
export HOME=$root XDG_RUNTIME_DIR=$root XDG_CONFIG_HOME=$root/config INSTANTWM_AUTOSTART=0
export INSTANTWM_SOCKET=$root/wm.sock INSTANTWM_SOCKET_BIND=$root/wm.sock
unset WAYLAND_DISPLAY
mkdir -p "$XDG_CONFIG_HOME"
cleanup() {
    local status=$?
    kill "$wm" 2>/dev/null || true
    if (( status )); then cat "$root/wm.log" >&2; fi
    rm -rf "$root"
}
trap cleanup EXIT
instantwm/instantwm --backend x11 >"$root/wm.log" 2>&1 &
wm=$!
for _ in {1..100}; do [[ -S $INSTANTWM_SOCKET ]] && break; sleep .05; done
test -S "$INSTANTWM_SOCKET"
ctl() { timeout 5 ctl/ctl "$@"; }
wait_for_size() {
    local actual
    for _ in {1..50}; do
        actual=$(ctl --json monitor list | python3 -I -c '
import json, sys
monitor, = json.load(sys.stdin)["MonitorList"]["0"]
print(monitor["width"], monitor["height"])')
        if [[ $actual == "$1 $2" ]]; then return; fi
        sleep .05
    done
    echo "Expected $1 $2, got $actual" >&2
    return 1
}
wait_for_size 1280 800
xrandr --newmode compact 40 800 840 968 1056 600 601 605 628
xrandr --addmode screen compact
xrandr --output screen --mode compact
wait_for_size 800 600
xrandr --output screen --mode 1280x800
wait_for_size 1280 800
echo 'The running WM followed both RandR mode changes.'
