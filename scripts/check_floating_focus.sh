#!/usr/bin/env bash
# Real pointer motion under X11. Create the float first so persistent order
# disagrees with the visible stacking layers. Run from any working directory.
set -euo pipefail
cd "$(dirname "$0")/.."
if [[ ${1:-} != --inside-xvfb ]]; then
    exec scripts/with_test_bus.sh scripts/with_test_x11.sh bash scripts/check_floating_focus.sh --inside-xvfb
fi
root=$(mktemp -d)
export HOME=$root XDG_RUNTIME_DIR=$root XDG_CONFIG_HOME=$root/config INSTANTWM_AUTOSTART=0
export INSTANTWM_SOCKET=$root/wm.sock INSTANTWM_SOCKET_BIND=$root/wm.sock
unset WAYLAND_DISPLAY
mkdir -p "$XDG_CONFIG_HOME"
cleanup() {
    local status=$?
    for pid in ${tile:-} ${floating:-} ${wm:-}; do kill "$pid" 2>/dev/null || true; done
    if (( status )); then cat "$root/wm.log" >&2; fi
    rm -rf "$root"
}
trap cleanup EXIT
instantwm/instantwm --backend x11 >"$root/wm.log" 2>&1 &
wm=$!
for _ in {1..100}; do [[ -S $INSTANTWM_SOCKET ]] && break; sleep .05; done
test -S "$INSTANTWM_SOCKET"
ctl() { timeout 5 ctl/ctl "$@"; }
wait_for_client() {
    for _ in {1..80}; do
        if ctl --json window list | python3 -I -c '
import json, sys
windows = json.load(sys.stdin)["WindowList"]["0"]
raise SystemExit(not any(w["title"] == sys.argv[1] and w["protocol"] == "x11" for w in windows))
' "$1"; then return; fi
        sleep .05
    done
    return 1
}
xdotool mousemove 550 350
xterm -title Float >"$root/float.log" 2>&1 &
floating=$!
wait_for_client Float
ctl action toggle_floating
xterm -title Tile >"$root/tile.log" 2>&1 &
tile=$!
wait_for_client Tile
sleep .5
ctl --json window list | python3 -I -c '
import json, sys
windows = {w["title"]: w for w in json.load(sys.stdin)["WindowList"]["0"]}
for name, placement in (("Float", "floating"), ("Tile", "tiling")):
    window = windows[name]
    assert window["state"]["placement"] == placement, window
    rect = window["geometry"]
    assert rect["x"] < 550 < 551 < rect["x"] + rect["w"], rect
    assert rect["y"] < 350 < rect["y"] + rect["h"], rect
    assert (rect["x"] <= 50 < rect["x"] + rect["w"]) == (name == "Tile"), rect
'
expect_focus() {
    local actual
    actual=$(xdotool getwindowfocus getwindowname)
    if [[ $actual != "$1" ]]; then
        echo "Expected focus on $1, got $actual" >&2
        exit 1
    fi
}
# Keyboard focus changes preserve the persistent stacking list.
ctl action focus_next
sleep .2
expect_focus Float
for x in 551 550 551; do
    xdotool mousemove "$x" 350
    sleep .15
    expect_focus Float
done
# A fix that simply pins focus to the float must fail here.
xdotool mousemove 50 350
sleep .2
expect_focus Tile
echo 'Floating focus survived one-pixel motion and followed the exposed tile.'
