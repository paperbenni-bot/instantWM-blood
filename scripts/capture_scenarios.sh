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
#   - windows/<id>.props     (WM_CLASS / WM_NAME / _MOTIF_WM_HINTS)
#   - windows/<id>.state     (placement/focus from the WM's IPC WindowList)
#   - meta.txt              (expectations consumed by analyze_screenshots.py)
#   - wm.log, clients.log   (process output)
# and finally tear the session down again (tracked PIDs, one process group
# per client/WM - nothing is killed by name).
#
# Usage:
#   scripts/capture_scenarios.sh [OUTDIR]
#
# Environment:
#   INSTANTWM_BIN   WM binary (default: <repo>/instantwm/instantwm)
#   SCENARIOS       space separated subset of the scenario names
#                   (default: tiling_1 tiling_2 tiling_3 tiling_4 floating tags overview menu)
#   SCREEN_W/H      Xvfb screen size (default 1600x900)
#   WAIT_TIMEOUT    seconds to wait for a client to become viewable (default 10)
#   SETTLE          extra seconds before each capture (default 0.8)
#
# Exit status: 0 when every scenario was captured, 1 on setup errors.  A client
# that never maps is *not* fatal: the capture still happens and the analyzer
# reports the mismatch.  Optional clients are substituted or skipped when not
# installed so the harness still captures the remaining scenarios.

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
ALL_SCENARIOS="tiling_1 tiling_2 tiling_3 tiling_4 floating tags overview menu"
SCENARIOS=${SCENARIOS:-$ALL_SCENARIOS}

DISP=
XVFB_PID=
WM_PID=
SESSION_SOCKET=
CLIENT_PIDS=()
CLIENT_NAMES=()
SESSION_DIR=
META_TILING=0
META_EXPECTED=0
META_BORDER=3
META_MENU=0
KITTY_STATUS=n/a
POST_CAPTURE_FN=

# Selected commands/classes for the generic clients (primary or fallback).
CLOCK_NAME=xclock
CLOCK_SEARCH=xclock
CLOCK_CMD=()
TERM_NAME=xterm
TERM_SEARCH=xterm
TERM_CMD=()
GTK_NAME=gtk3-demo
GTK_CMD=()
MESSAGE_NAME=xmessage
MESSAGE_CMD=()
HAVE_XEYES=0

die() { echo "capture_scenarios: $*" >&2; exit 1; }

log() { echo "[capture] $*" >&2; }

have() { command -v "$1" >/dev/null 2>&1; }

# Pick primary clients, substituting another real X client when one is not
# installed.  tiling_3/floating lose the CSD-borderless coverage when
# gtk3-demo is absent, but every scenario still captures a valid layout.
detect_clients() {
    if have xclock; then
        CLOCK_CMD=(xclock -geometry 360x360)
    elif have xmessage; then
        log "xclock not found; substituting xmessage"
        CLOCK_NAME=xmessage CLOCK_SEARCH=xmessage
        CLOCK_CMD=(xmessage -geometry 360x360 "xclock substitute")
    elif have xeyes; then
        log "xclock not found; substituting xeyes"
        CLOCK_NAME=xeyes CLOCK_SEARCH=xeyes
        CLOCK_CMD=(xeyes -geometry 360x360)
    elif have xterm; then
        log "xclock not found; substituting xterm"
        CLOCK_NAME=xterm CLOCK_SEARCH=xterm
        CLOCK_CMD=(xterm -geometry 40x12)
    elif have kitty; then
        log "xclock not found; substituting kitty"
        CLOCK_NAME=kitty CLOCK_SEARCH=kitty
        CLOCK_CMD=(kitty -o confirm_os_window_close=0)
    else
        die "no usable X client found (need one of xclock, xmessage, xeyes, xterm, kitty)"
    fi

    if have xterm; then
        TERM_CMD=(xterm -geometry 70x22)
    elif have kitty; then
        log "xterm not found; substituting kitty"
        TERM_NAME=kitty TERM_SEARCH=kitty
        TERM_CMD=(kitty -o confirm_os_window_close=0)
    elif have xmessage; then
        log "xterm not found; substituting xmessage"
        TERM_NAME=xmessage TERM_SEARCH=xmessage
        TERM_CMD=(xmessage -geometry 520x300 "xterm substitute")
    elif have xclock; then
        log "xterm not found; substituting xclock"
        TERM_NAME=xclock TERM_SEARCH=xclock
        TERM_CMD=(xclock -geometry 360x360)
    else
        TERM_NAME=$CLOCK_NAME TERM_SEARCH=$CLOCK_SEARCH
        TERM_CMD=("${CLOCK_CMD[@]}")
    fi

    if have gtk3-demo; then
        GTK_CMD=(gtk3-demo)
    elif have xmessage; then
        log "gtk3-demo not found; substituting xmessage (CSD borderless coverage skipped)"
        GTK_NAME=xmessage
        GTK_CMD=(xmessage -geometry 420x300 "gtk3-demo substitute")
    else
        log "gtk3-demo not found; substituting $CLOCK_NAME (CSD borderless coverage skipped)"
        GTK_NAME=$CLOCK_NAME
        GTK_CMD=("${CLOCK_CMD[@]}")
    fi

    if have xmessage; then
        MESSAGE_CMD=(xmessage -geometry 320x140+520+320 "floating dialog")
    elif have xterm; then
        log "xmessage not found; substituting xterm"
        MESSAGE_NAME=xterm
        MESSAGE_CMD=(xterm -geometry 36x10)
    else
        log "xmessage not found; substituting $CLOCK_NAME"
        MESSAGE_NAME=$CLOCK_NAME
        MESSAGE_CMD=("${CLOCK_CMD[@]}")
    fi

    if have xeyes; then HAVE_XEYES=1; fi
}

launch_clock() { launch "$CLOCK_NAME" "${CLOCK_CMD[@]}"; }
launch_term() { launch "$TERM_NAME" "${TERM_CMD[@]}"; }
launch_gtk() { launch "$GTK_NAME" "${GTK_CMD[@]}"; }
launch_message() { launch "$MESSAGE_NAME" "${MESSAGE_CMD[@]}"; }

# Fourth tile for tiling_4/tags: kitty if it maps, else xeyes, else a second
# generic client so the expected window count is still exercised.
launch_extra() {
    if [ "$HAVE_XEYES" = 1 ]; then
        launch xeyes xeyes -geometry 240x240
    else
        log "xeyes not found; substituting $CLOCK_NAME"
        launch_clock
    fi
}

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
    SESSION_SOCKET="$SESSION_DIR/wm.sock"
    env -u WAYLAND_DISPLAY -u WAYLAND_SOCKET DISPLAY="$DISP" \
        INSTANTWM_SOCKET_BIND="$SESSION_SOCKET" "$WM_BIN" --backend x11 \
        >"$SESSION_DIR/wm.log" 2>&1 &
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
        kill -TERM -- "-$WM_PID" 2>/dev/null || kill -TERM "$WM_PID" 2>/dev/null
    fi
    for i in "${!CLIENT_PIDS[@]}"; do
        pid=${CLIENT_PIDS[$i]}
        kill -TERM -- "-$pid" 2>/dev/null || kill -TERM "$pid" 2>/dev/null
    done
    sleep 0.4
    if [ -n "$WM_PID" ]; then
        kill -KILL -- "-$WM_PID" 2>/dev/null || kill -KILL "$WM_PID" 2>/dev/null
    fi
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
    if [ -n "$SESSION_SOCKET" ]; then rm -f "$SESSION_SOCKET" 2>/dev/null || true; fi
    WM_PID=
    SESSION_SOCKET=
    CLIENT_PIDS=()
    CLIENT_NAMES=()
    # Wait for the X server to drop the destroyed windows.
    for i in $(seq 1 50); do
        if [ -z "$(visible_wins)" ]; then return 0; fi
        sleep 0.1
    done
    log "warning: windows from the previous session are still mapped"
}

CAPTURE_ENV=$(mktemp -d)
export HOME="$CAPTURE_ENV/home"
export XDG_CONFIG_HOME="$CAPTURE_ENV/config"
export XDG_RUNTIME_DIR="$CAPTURE_ENV/run"
export INSTANTWM_AUTOSTART=0
mkdir -p "$HOME" "$XDG_CONFIG_HOME" "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
unset WAYLAND_DISPLAY WAYLAND_SOCKET DBUS_SESSION_BUS_ADDRESS SWAYSOCK

cleanup_all() {
    teardown_session
    stop_xvfb
    rm -rf "$CAPTURE_ENV"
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

# PIDs of mapped, non-override-redirect top-level windows that are on screen.
# Hidden-tag windows stay mapped but are parked at x = -2*outer_width by the
# WM's visibility plan, so those are not "visible" for waits/counts.
is_onscreen_win() {
    local info=$1 x y w h b
    x=$(awk '/^  Absolute upper-left X:/ {print $NF}' <<<"$info")
    y=$(awk '/^  Absolute upper-left Y:/ {print $NF}' <<<"$info")
    w=$(awk '/^  Width:/ {print $NF}' <<<"$info")
    h=$(awk '/^  Height:/ {print $NF}' <<<"$info")
    b=$(awk '/^  Border width:/ {print $NF}' <<<"$info")
    [ -z "$x" ] && x=0
    [ -z "$y" ] && y=0
    [ -z "$w" ] && w=0
    [ -z "$h" ] && h=0
    [ -z "$b" ] && b=0
    local outer_w=$((w + 2 * b)) outer_h=$((h + 2 * b))
    [ $((x + outer_w)) -le 0 ] && return 1
    [ $((y + outer_h)) -le 0 ] && return 1
    [ "$x" -ge "$SCREEN_W" ] && return 1
    [ "$y" -ge "$SCREEN_H" ] && return 1
    return 0
}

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
        is_onscreen_win "$info" || continue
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

# Geometry signature of every visible mapped managed window.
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

# Focus a managed client through the WM's IPC Window.Focus path. xdotool's
# windowfocus sends a raw XSetInputFocus that the WM intentionally rejects
# (clients must not steal focus), and windowactivate relies on EWMH; the IPC
# path is deterministic for harness setup. Falls back to xdotool when IPC is
# unavailable.
wm_focus_window() {
    local wid=$1
    [ -n "$SESSION_SOCKET" ] || return 1
    INSTANTWM_SOCKET="$SESSION_SOCKET" python3 - "$wid" <<'PY'
import json, os, socket, sys
wid = int(sys.argv[1])
sock = socket.socket(socket.AF_UNIX)
sock.settimeout(2.0)
try:
    sock.connect(os.environ["INSTANTWM_SOCKET"])
    req = {"version": "0.1.0", "ignore_version": True,
           "command": {"Window": {"0": {"Focus": {"window_id": wid}}}}}
    sock.sendall((json.dumps(req) + "\n").encode())
    sock.shutdown(socket.SHUT_WR)
    data = b""
    while True:
        chunk = sock.recv(65536)
        if not chunk:
            break
        data += chunk
    ok = json.loads(data.decode()) == "Ok"
except Exception:
    ok = False
finally:
    sock.close()
sys.exit(0 if ok else 1)
PY
}

wm_run_action() {
    local action=$1
    [ -n "$SESSION_SOCKET" ] || return 1
    INSTANTWM_SOCKET="$SESSION_SOCKET" python3 - "$action" <<'PY'
import json, os, socket, sys
action = sys.argv[1]
sock = socket.socket(socket.AF_UNIX)
sock.settimeout(2.0)
try:
    sock.connect(os.environ["INSTANTWM_SOCKET"])
    req = {"version": "0.1.0", "ignore_version": True,
           "command": {"RunAction": {"name": action, "args": []}}}
    sock.sendall((json.dumps(req) + "\n").encode())
    sock.shutdown(socket.SHUT_WR)
    data = b""
    while True:
        chunk = sock.recv(65536)
        if not chunk:
            break
        data += chunk
    ok = json.loads(data.decode()) == "Ok"
except Exception:
    ok = False
finally:
    sock.close()
sys.exit(0 if ok else 1)
PY
}

focus_class() {
    local cls=$1
    local wid
    wid=$(xdotool search --class "$cls" 2>/dev/null | head -n 1)
    [ -z "$wid" ] && wid=$(xdotool search --classname "$cls" 2>/dev/null | head -n 1)
    [ -z "$wid" ] && wid=$(xdotool search --name "$cls" 2>/dev/null | head -n 1)
    if [ -n "$wid" ]; then
        if ! wm_focus_window "$wid"; then
            xdotool windowactivate "$wid" 2>/dev/null || xdotool windowfocus "$wid" 2>/dev/null
        fi
        sleep 0.4
        return 0
    fi
    return 1
}

# ---------------------------------------------------------------------------
# Capture
# ---------------------------------------------------------------------------

# Record each managed window's placement and focus flag from the WM's IPC
# Window List into windows/<id>.state. The analyzer uses these to pick the
# expected focus-aware border colour (normal/tile_focus/float_focus).
write_window_states() {
    [ -n "$SESSION_SOCKET" ] || return 1
    INSTANTWM_SOCKET="$SESSION_SOCKET" python3 - "$SESSION_DIR/windows" <<'PY'
import json, os, socket, sys
outdir = sys.argv[1]
sock = socket.socket(socket.AF_UNIX)
sock.settimeout(2.0)
try:
    sock.connect(os.environ["INSTANTWM_SOCKET"])
    req = {"version": "0.1.0", "ignore_version": True,
           "command": {"Window": {"0": {"List": {}}}}}
    sock.sendall((json.dumps(req) + "\n").encode())
    sock.shutdown(socket.SHUT_WR)
    data = b""
    while True:
        chunk = sock.recv(65536)
        if not chunk:
            break
        data += chunk
    resp = json.loads(data.decode())
    windows = resp["WindowList"]["0"]
    for w in windows:
        wid = int(w["id"])
        state = w.get("state", {})
        placement = state.get("placement", "tiling")
        focused = bool(w.get("is_focused", False))
        path = os.path.join(outdir, f"0x{wid:x}.state")
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(f"placement={placement}\n")
            fh.write(f"focused={'true' if focused else 'false'}\n")
except Exception as exc:
    sys.stderr.write(f"capture_scenarios: window state query failed: {exc}\n")
    sys.exit(1)
finally:
    sock.close()
PY
}

capture() {
    local name=$1
    sleep "$SETTLE"
    log "  capturing $name"
    if ! write_window_states; then
        log "  warning: could not record WM window state for $name"
    fi
    import -window root "$SESSION_DIR/screen.png"
    xwininfo -root -children >"$SESSION_DIR/root-children.txt" 2>&1
    local w
    for w in $(xwininfo -root -children 2>/dev/null | awk '/^     0x/{print $1}'); do
        xwininfo -id "$w" >"$SESSION_DIR/windows/$w.xwininfo" 2>&1
        xprop -id "$w" WM_CLASS WM_NAME _NET_WM_NAME _MOTIF_WM_HINTS \
            >"$SESSION_DIR/windows/$w.props" 2>&1
    done
    local focused
    focused=$(xprop -root _NET_ACTIVE_WINDOW 2>/dev/null \
        | sed -n 's/.*window id # *\(0x[0-9a-fA-F]*\).*/\1/p' | head -n 1)
    cat >"$SESSION_DIR/meta.txt" <<EOF
scenario=$name
screen=${SCREEN_W}x${SCREEN_H}
bar_height=$BAR_H
tiling=$META_TILING
expected_visible=$META_EXPECTED
expected_border=$META_BORDER
kitty=$KITTY_STATUS
expected_menu=$META_MENU
focused_window=${focused:-none}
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
    META_MENU=0
    POST_CAPTURE_FN=
    if ! start_wm; then
        teardown_session
        return 1
    fi
    "$body"
    capture "$name"
    if [ -n "$POST_CAPTURE_FN" ]; then "$POST_CAPTURE_FN"; fi
    teardown_session
}

# ---------------------------------------------------------------------------
# Scenario bodies
# ---------------------------------------------------------------------------

body_tiling_1() {
    launch_clock
    wait_visible 1
}

body_tiling_2() {
    launch_clock
    wait_visible 1
    launch_term
    wait_visible 2
}

body_tiling_3() {
    launch_clock
    wait_visible 1
    launch_term
    wait_visible 2
    launch_gtk
    wait_visible 3
}

body_tiling_4() {
    launch_clock
    wait_visible 1
    launch_term
    wait_visible 2
    launch_gtk
    wait_visible 3
    if have kitty && try_launch kitty kitty -o confirm_os_window_close=0; then
        KITTY_STATUS=mapped
    else
        KITTY_STATUS=skipped
        launch_extra
    fi
    wait_visible 4
}

body_floating() {
    launch_clock
    wait_visible 1
    launch_term
    wait_visible 2
    launch_gtk
    wait_visible 3
    # exercise the toggle on a tiled window: it leaves the tiling tree and
    # keeps its rect (no preferred size is recorded), so center it to make
    # the float visible
    focus_class "$TERM_SEARCH" || focus_class "$CLOCK_SEARCH"
    send_chord_until_change "super+shift" "space"
    send_chord "super+alt" "w"
    # a real dialog floats on top without any WM interaction
    launch_message
    wait_visible 4
    # Leave the floated window focused so the capture checks float_focus on
    # its border while the tiled dialog carries the normal unfocused colour.
    focus_class "$TERM_SEARCH" || focus_class "$CLOCK_SEARCH"
}

body_tags() {
    launch_clock
    wait_visible 1
    send_chord_until_change "super" "2"
    launch_term
    wait_visible 1
    if have kitty && try_launch kitty kitty -o confirm_os_window_close=0; then
        KITTY_STATUS=mapped
    else
        KITTY_STATUS=skipped
        launch_extra
    fi
    wait_visible 2
}

body_overview() {
    launch_clock
    wait_visible 1
    launch_term
    wait_visible 2
    send_chord_until_change "super" "e"
    sleep 1.2
}

body_menu() {
    launch_clock
    wait_visible 1
    launch_term
    wait_visible 2
    META_MENU=1
    POST_CAPTURE_FN=close_menu
    if ! wm_run_action layout_menu; then
        log "  warning: layout_menu action failed"
        return 0
    fi
    # instantmenu's chooser is an override-redirect dmenu-class window; wait
    # for it to map and draw before the capture.
    local deadline=$((SECONDS + 4))
    while [ "$SECONDS" -lt "$deadline" ]; do
        if xwininfo -root -children 2>/dev/null | grep -q '"dmenu" "dmenu"'; then
            sleep 0.4
            return 0
        fi
        sleep 0.1
    done
    log "  warning: instantmenu chooser did not appear"
}

close_menu() {
    xdotool key Escape 2>/dev/null || true
    sleep 0.4
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

[ -x "$WM_BIN" ] || die "WM binary not found or not executable: $WM_BIN (set INSTANTWM_BIN)"
for cmd in Xvfb xdotool xwininfo xprop xdpyinfo import python3; do
    command -v "$cmd" >/dev/null || die "$cmd is required"
done

detect_clients

if ! have instantmenu; then
    log "instantmenu not found; skipping menu scenario"
    SCENARIOS=$(for s in $SCENARIOS; do
        [ "$s" = "menu" ] || printf '%s ' "$s"
    done)
fi

start_xvfb

status=0
run_scenario tiling_1 1 1 0 body_tiling_1 || status=1
run_scenario tiling_2 1 2 3 body_tiling_2 || status=1
run_scenario tiling_3 1 3 3 body_tiling_3 || status=1
run_scenario tiling_4 1 4 3 body_tiling_4 || status=1
run_scenario floating 0 4 3 body_floating || status=1
run_scenario tags 1 2 3 body_tags || status=1
run_scenario overview 0 2 3 body_overview || status=1
run_scenario menu 0 2 3 body_menu || status=1

log "captures written to $OUT"
exit "$status"
