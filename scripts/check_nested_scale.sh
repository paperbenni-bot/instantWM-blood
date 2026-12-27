#!/usr/bin/env bash
set -euo pipefail
# Move a single nested WM between live, differently scaled Sway outputs.
cd "$(dirname "$0")/.."
if [[ ${1:-} != --private-session ]]; then
    exec scripts/with_test_bus.sh bash scripts/check_nested_scale.sh --private-session
fi
root=$(mktemp -d)
export HOME=$root XDG_RUNTIME_DIR=$root XDG_CONFIG_HOME=$root/config INSTANTWM_AUTOSTART=0
export INSTANTWM_SOCKET=$root/wm.sock INSTANTWM_SOCKET_BIND=$root/wm.sock
unset DISPLAY WAYLAND_DISPLAY SWAYSOCK
mkdir -p "$XDG_CONFIG_HOME"
cleanup() {
    local status=$?
    if [[ -n ${wm:-} ]]; then kill "$wm" 2>/dev/null || true; fi
    if [[ -n ${parent:-} ]]; then kill "$parent" 2>/dev/null || true; fi
    if (( status )); then tail -n 12 "$root"/*.log >&2; fi
    rm -rf "$root"
}
trap cleanup EXIT
cat >"$root/sway.conf" <<'CONF'
xwayland disable
default_border none
output HEADLESS-1 mode 1000x600 scale 1 pos 0 0
output HEADLESS-2 mode 2000x1200 scale 2 pos 1000 0
focus output HEADLESS-1
CONF
WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=2 WLR_RENDERER=pixman sway -c "$root/sway.conf" >"$root/sway.log" 2>&1 &
parent=$!
for _ in {1..100}; do
    for socket in "$root"/sway-ipc.*.sock; do
        if [[ -S $socket ]]; then export SWAYSOCK=$socket; break 2; fi
    done
    sleep .05
done
test -n "${SWAYSOCK:-}"
for socket in "$root"/wayland-*; do
    if [[ -S $socket ]]; then export WAYLAND_DISPLAY=${socket##*/}; break; fi
done
test -n "${WAYLAND_DISPLAY:-}"
swaymsg -q focus output HEADLESS-1
instantwm/instantwm --backend nested >"$root/wm.log" 2>&1 &
wm=$!

expect_size() {
    local expected="$1 $2" size=""
    for _ in {1..100}; do
        kill -0 "$wm"
        if [[ -S $INSTANTWM_SOCKET ]]; then
            size=$(timeout 3 ctl/ctl --json monitor list | python3 -I -c '
import json, sys
output, = json.load(sys.stdin)["MonitorList"]["0"]
print(output["width"], output["height"])')
            if [[ $size == "$expected" ]]; then
                echo "Nested workspace $size"
                return 0
            fi
        fi
        sleep .05
    done
    echo "Expected $expected, got $size" >&2
    return 1
}

# The parent surfaces are both 1000x600. Only the scale changes on move.
expect_size 1000 600
swaymsg -q '[app_id="instantwm"] move container to output HEADLESS-2'
expect_size 500 300
# The parent also reconfigures its surface when scale changes in place.
swaymsg -q output HEADLESS-2 scale 1
expect_size 2000 1200
swaymsg -q output HEADLESS-2 scale 2
expect_size 500 300
swaymsg -q output HEADLESS-2 disable
expect_size 1000 600
swaymsg -q output HEADLESS-2 enable
swaymsg -q '[app_id="instantwm"] move container to output HEADLESS-2'
expect_size 500 300
swaymsg -q '[app_id="instantwm"] move container to output HEADLESS-1'
expect_size 1000 600
# A straddling window uses the larger scale until it leaves that output.
swaymsg -q '[app_id="instantwm"] floating enable, resize set 800 400, move absolute position 600 100'
expect_size 400 200
swaymsg -q '[app_id="instantwm"] move absolute position 50 100'
expect_size 800 400
kill "$parent"
wait "$parent" || true
parent=
timeout 5 tail --pid="$wm" -f /dev/null
wait "$wm"
wm=
test ! -S "$INSTANTWM_SOCKET"
