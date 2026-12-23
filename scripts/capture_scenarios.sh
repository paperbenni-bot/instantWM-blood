#!/usr/bin/env bash
# capture_scenarios.sh - scripted Xvfb screenshot capture for the instantWM
# Blood port.
#
# Each scenario runs in a fresh WM session on one shared Xvfb (1600x900x24):
# start the WM, launch a scripted mix of X clients, wait for the layout to
# settle, then capture
#   - screen.png            (import -window root)
#   - root-children.txt     (xwininfo -root -children)
#   - windows/<id>.xwininfo  (geometry, border, map state per top level)
#   - windows/<id>.props     (WM_CLASS / WM_NAME for identification)
#   - meta.txt              (expectations consumed by analyze_screenshots.py)
#   - wm.log, clients.log   (process output)
# and finally tear the session down again (tracked PIDs, one process group
# per client - nothing is killed by name).
#
# Usage:
#   scripts/capture_scenarios.sh [OUTDIR]
#
# Environment:
#   INSTANTWM_BIN   WM binary (default: <repo>/instantwm/instantwm)
#   SCENARIOS       space separated subset of the scenario names
#                   (default: tiling_1 tiling_2 tiling_3 tiling_4 floating tags overview)
#   SCREEN_W/H      Xvfb screen size (default 1600x900)
#   WAIT_TIMEOUT    seconds to wait for a client to become viewable (default 10)
#   SETTLE          extra seconds before each capture (default 0.8)
#
# Exit status: 0 when every scenario was captured, 1 on setup errors.  A client
# that never maps is *not* fatal: the capture still happens and the analyzer
# reports the mismatch.

set -u
set -m # job control: every background job gets its own process group

REPO_ROOT=$(cd "$(dirname "$0")/.." && pwd)

OUT=${1:-${OUT:-/tmp/instantwm-scenarios}}
WM_BIN=${INSTANTWM_BIN:-$REPO_ROOT/instantwm/instantwm}
SCREEN_W=${SCREEN_W:-1600}
SCREEN_H=${SCREEN_H:-900}
BAR_H=${BAR_H:-33}
WAIT_TIMEOUT=${WAIT_TIMEOUT:-10}
SETTLE=${SETTLE:-0.8}
ALL_SCENARIOS="tiling_1 tiling_2 tiling_3 tiling_4 floating tags overview"
SCENARIOS=${SCENARIOS:-$ALL_SCENARIOS}

DISP=
XVFB_PID=
WM_PID=
CLIENT_PIDS=()
CLIENT_NAMES=()
SESSION_DIR=
META_TILING=0
META_EXPECTED=0
META_BORDER=3
KITTY_STATUS=n/a

die() { echo "capture_scenarios: $*" >&2; exit 1; }

log() { echo "[capture] $*" >&2; }

# ---------------------------------------------------------------------------
# Xvfb / session lifecycle
# ---------------------------------------------------------------------------

choose_display() {
    local n
    for n in $(seq 90 140); do
        if [ ! -e "/tmp/.X${n}-lock" ]; then
            DISP=":${n}"
            return 0
        fi
    done
    return 1
}

start_xvfb() {
    mkdir -p "$OUT"
    choose_display || die "no free X display in :90..:140"
    log "Xvfb on $DISP (${SCREEN_W}x${SCREEN_H}x24)"
    Xvfb "$DISP" -screen 0 "${SCREEN_W}x${SCREEN_H}x24" -nolisten tcp \
        >"$OUT/xvfb.log" 2>&1 &
    XVFB_PID=$!
    export DISPLAY=$DISP
    local i
    for i in $(seq 1 100); do
        if xdpyinfo >/dev/null 2>&1; then return 0; fi
        sleep 0.1
    done
    die "Xvfb did not come up on $DISP"
}

stop_xvfb() {
    if [ -n "$XVFB_PID" ]; then
        kill -TERM "$XVFB_PID" 2>/dev/null
        wait "$XVFB_PID" 2>/dev/null
        XVFB_PID=
    fi
}

start_wm() {
    DISPLAY=$DISP "$WM_BIN" >"$SESSION_DIR/wm.log" 2>&1 &
    WM_PID=$!
    # The bar is created during session setup; wait for it so the first
    # client is never launched before the WM handles events.
    local i
    for i in $(seq 1 100); do
        if xwininfo -root -children 2>/dev/null | grep -q "${SCREEN_W}x${BAR_H}+0+0"; then
            return 0
        fi
        if ! kill -0 "$WM_PID" 2>/dev/null; then
            log "WM exited during startup (see $SESSION_DIR/wm.log)"
            WM_PID=
            return 1
        fi
        sleep 0.1
    done
    log "bar window did not appear"
    return 1
}

# Kill the WM and every client of the current session, each via its own
# process group. Never touches unrelated processes.
teardown_session() {
    local i pid
    if [ -n "$WM_PID" ]; then
        kill -TERM "$WM_PID" 2>/dev/null
    fi
    for i in "${!CLIENT_PIDS[@]}"; do
        pid=${CLIENT_PIDS[$i]}
        kill -TERM -- "-$pid" 2>/dev/null || kill -TERM "$pid" 2>/dev/null
    done
    sleep 0.4
    if [ -n "$WM_PID" ]; then kill -KILL "$WM_PID" 2>/dev/null; fi
    for i in "${!CLIENT_PIDS[@]}"; do
        pid=${CLIENT_PIDS[$i]}
        kill -KILL -- "-$pid" 2>/dev/null
    done
    # Reap only this session's children: a bare `wait` would also block on the
    # long-running Xvfb.
    if [ -n "$WM_PID" ]; then wait "$WM_PID" 2>/dev/null; fi
    for i in "${!CLIENT_PIDS[@]}"; do
        wait "${CLIENT_PIDS[$i]}" 2>/dev/null
    done
    WM_PID=
    CLIENT_PIDS=()
    CLIENT_NAMES=()
    # Wait for the X server to drop the destroyed windows.
    for i in $(seq 1 50); do
        if [ -z "$(visible_wins)" ]; then return 0; fi
        sleep 0.1
    done
    log "warning: windows from the previous session are still mapped"
}

cleanup_all() {
    teardown_session
    stop_xvfb
}
trap cleanup_all EXIT
trap 'cleanup_all; exit 130' INT TERM

# ---------------------------------------------------------------------------
# Clients / observation
# ---------------------------------------------------------------------------

launch() {
    local name=$1
    shift
    "$@" >>"$SESSION_DIR/clients.log" 2>&1 &
    local pid=$!
    CLIENT_PIDS+=("$pid")
    CLIENT_NAMES+=("$name")
    log "  launched $name (pid $pid)"
}

# PIDs of mapped, non-override-redirect top-level windows (managed clients).
visible_wins() {
    local w info
    for w in $(xwininfo -root -children 2>/dev/null | awk '/^     0x/{print $1}'); do
        info=$(xwininfo -id "$w" 2>/dev/null) || continue
        case "$info" in
            *"Map State: IsViewable"*) ;;
            *) continue ;;
        esac
        case "$info" in
            *"Override Redirect State: yes"*) continue ;;
        esac
        echo "$w"
    done
}

visible_count() { visible_wins | wc -l | tr -d ' '; }

wait_visible() {
    local want=$1 timeout=${2:-$WAIT_TIMEOUT}
    local deadline=$((SECONDS + timeout))
    while [ "$SECONDS" -lt "$deadline" ]; do
        if [ "$(visible_count)" -ge "$want" ]; then return 0; fi
        sleep 0.2
    done
    log "  warning: only $(visible_count)/$want clients visible after ${timeout}s"
    return 1
}

# Launch a client that may be unavailable (kitty needs GL). If it never maps,
# kill it and report failure so the caller can fall back.
try_launch() {
    local name=$1
    shift
    local before
    before=$(visible_count)
    launch "$name" "$@"
    local pid=${CLIENT_PIDS[${#CLIENT_PIDS[@]}-1]}
    local deadline=$((SECONDS + 4))
    while [ "$SECONDS" -lt "$deadline" ]; do
        if [ "$(visible_count)" -gt "$before" ]; then return 0; fi
        sleep 0.2
    done
    kill -TERM -- "-$pid" 2>/dev/null || kill -TERM "$pid" 2>/dev/null
    log "  $name did not map, continuing without it"
    return 1
}

# Send a chord with the modifier presses spaced out from the key press.
# xdotool's default zero-delay sequence is racy under XTEST - the key event can
# be processed before the modifier state updates, so the WM's passive grab
# (Super+e, ...) does not match and the key goes to the focused client.
send_chord() {
    local chord=$1 key=$2
    local mod
    local parts
    IFS='+' read -r -a parts <<<"$chord"
    for mod in "${parts[@]}"; do xdotool keydown "$mod" 2>/dev/null; done
    sleep 0.15
    xdotool key "$key" 2>/dev/null
    sleep 0.15
    for mod in "${parts[@]}"; do xdotool keyup "$mod" 2>/dev/null; done
    sleep 0.2
}

# Geometry signature of every mapped managed window.
sig_visible() {
    local w
    for w in $(visible_wins); do
        echo "$w $(xwininfo -id "$w" 2>/dev/null | awk '
            /^  Absolute upper-left X:/ {x=$NF}
            /^  Absolute upper-left Y:/ {y=$NF}
            /^  Width:/ {w=$NF}
            /^  Height:/ {h=$NF}
            /^  Border width:/ {b=$NF}
            END {print x, y, w, h, b}')"
    done
}

# Send a chord until the visible layout changes (or give up). Returns 0 when a
# change was observed, so a dropped key press is retried instead of silently
# producing a wrong screenshot.
send_chord_until_change() {
    local chord=$1 key=$2 tries=${3:-6}
    local before
    before=$(sig_visible)
    local i=0
    while [ "$i" -lt "$tries" ]; do
        send_chord "$chord" "$key"
        local deadline=$((SECONDS + 2))
        while [ "$SECONDS" -lt "$deadline" ]; do
            if [ "$(sig_visible)" != "$before" ]; then return 0; fi
            sleep 0.1
        done
        i=$((i + 1))
    done
    log "  warning: chord $chord+$key had no visible effect after $tries tries"
    return 1
}

focus_class() {
    local cls=$1
    local wid
    wid=$(xdotool search --class "$cls" 2>/dev/null | head -n 1)
    [ -z "$wid" ] && wid=$(xdotool search --classname "$cls" 2>/dev/null | head -n 1)
    [ -z "$wid" ] && wid=$(xdotool search --name "$cls" 2>/dev/null | head -n 1)
    if [ -n "$wid" ]; then
        xdotool windowfocus "$wid" 2>/dev/null
        sleep 0.4
        return 0
    fi
    return 1
}

# ---------------------------------------------------------------------------
# Capture
# ---------------------------------------------------------------------------

capture() {
    local name=$1
    sleep "$SETTLE"
    log "  capturing $name"
    import -window root "$SESSION_DIR/screen.png"
    xwininfo -root -children >"$SESSION_DIR/root-children.txt" 2>&1
    local w
    for w in $(xwininfo -root -children 2>/dev/null | awk '/^     0x/{print $1}'); do
        xwininfo -id "$w" >"$SESSION_DIR/windows/$w.xwininfo" 2>&1
        xprop -id "$w" WM_CLASS WM_NAME _NET_WM_NAME >"$SESSION_DIR/windows/$w.props" 2>&1
    done
    cat >"$SESSION_DIR/meta.txt" <<EOF
scenario=$name
screen=${SCREEN_W}x${SCREEN_H}
bar_height=$BAR_H
tiling=$META_TILING
expected_visible=$META_EXPECTED
expected_border=$META_BORDER
kitty=$KITTY_STATUS
EOF
}

# run_scenario NAME TILING EXPECTED_VISIBLE EXPECTED_BORDER BODY_FN
run_scenario() {
    local name=$1 tiling=$2 expected=$3 border=$4 body=$5
    case " $SCENARIOS " in
        *" $name "*) ;;
        *) return 0 ;;
    esac
    log "scenario $name"
    SESSION_DIR="$OUT/$name"
    rm -rf "$SESSION_DIR"
    mkdir -p "$SESSION_DIR/windows"
    META_TILING=$tiling
    META_EXPECTED=$expected
    META_BORDER=$border
    if ! start_wm; then
        teardown_session
        return 1
    fi
    "$body"
    capture "$name"
    teardown_session
}

# ---------------------------------------------------------------------------
# Scenario bodies
# ---------------------------------------------------------------------------

body_tiling_1() {
    launch xclock xclock -geometry 360x360
    wait_visible 1
}

body_tiling_2() {
    launch xclock xclock -geometry 360x360
    wait_visible 1
    launch xterm xterm -geometry 70x22
    wait_visible 2
}

body_tiling_3() {
    launch xclock xclock -geometry 360x360
    wait_visible 1
    launch xterm xterm -geometry 70x22
    wait_visible 2
    launch gtk3-demo gtk3-demo
    wait_visible 3
}

body_tiling_4() {
    launch xclock xclock -geometry 360x360
    wait_visible 1
    launch xterm xterm -geometry 70x22
    wait_visible 2
    launch gtk3-demo gtk3-demo
    wait_visible 3
    if try_launch kitty kitty -o confirm_os_window_close=0; then
        KITTY_STATUS=mapped
    else
        KITTY_STATUS=skipped
        launch xeyes xeyes -geometry 240x240
    fi
    wait_visible 4
}

body_floating() {
    launch xclock xclock -geometry 360x360
    wait_visible 1
    launch xterm xterm -geometry 70x22
    wait_visible 2
    launch gtk3-demo gtk3-demo
    wait_visible 3
    # exercise the toggle on a tiled window: it leaves the tiling tree and
    # keeps its rect (no preferred size is recorded), so center it to make
    # the float visible
    focus_class xterm || focus_class xclock
    send_chord_until_change "super+shift" "space"
    send_chord "super+alt" "w"
    # a real dialog floats on top without any WM interaction
    launch xmessage xmessage -geometry 320x140+520+320 "floating dialog"
    wait_visible 4
}

body_tags() {
    launch xclock xclock -geometry 360x360
    wait_visible 1
    send_chord_until_change "super" "2"
    launch xterm xterm -geometry 60x18
    wait_visible 1
    if try_launch kitty kitty -o confirm_os_window_close=0; then
        KITTY_STATUS=mapped
    else
        KITTY_STATUS=skipped
        launch xclock xclock -geometry 300x300
    fi
    wait_visible 2
}

body_overview() {
    launch xclock xclock -geometry 360x360
    wait_visible 1
    launch xterm xterm -geometry 60x18
    wait_visible 2
    send_chord_until_change "super" "e"
    sleep 1.2
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

[ -x "$WM_BIN" ] || die "WM binary not found or not executable: $WM_BIN (set INSTANTWM_BIN)"
command -v Xvfb >/dev/null || die "Xvfb is required"
command -v xdotool >/dev/null || die "xdotool is required"
command -v import >/dev/null || die "ImageMagick import is required"

start_xvfb

run_scenario tiling_1 1 1 0 body_tiling_1
run_scenario tiling_2 1 2 3 body_tiling_2
run_scenario tiling_3 1 3 3 body_tiling_3
run_scenario tiling_4 1 4 3 body_tiling_4
run_scenario floating 0 4 3 body_floating
run_scenario tags 1 2 3 body_tags
run_scenario overview 0 2 3 body_overview

log "captures written to $OUT"
