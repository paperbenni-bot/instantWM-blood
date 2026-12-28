#!/usr/bin/env bash
# Exercise both release entry points against a private headless Weston, plus
# an XWayland xterm tag-switch pixel check through instantWM's screencopy.
set -euo pipefail
cd "$(dirname "$0")/.."
if [[ ${1:-} != --private-session ]]; then
    exec scripts/with_test_bus.sh bash scripts/check_nested_session.sh --private-session
fi
scripts/check_backend_conformance.py
scripts/check_wayland_protocols.py
root=$(mktemp -d)
cc=${BLOOD_CC:-clang-19}
"$cc" -std=c11 -Wall -Wextra -Iinstantwm/protocols scripts/nested_capture.c \
    instantwm/protocols/wayland_protocols.c -lwayland-client -o "$root/capture"
export HOME=$root XDG_RUNTIME_DIR=$root XDG_CONFIG_HOME=$root/config INSTANTWM_AUTOSTART=0
export INSTANTWM_SOCKET=$root/wm.sock INSTANTWM_SOCKET_BIND=$root/wm.sock
unset DISPLAY WAYLAND_DISPLAY
mkdir -p "$XDG_CONFIG_HOME"
cleanup() {
    local status=$?
    if [[ -n ${probe:-} ]]; then kill "$probe" 2>/dev/null || true; fi
    if [[ -n ${wm:-} ]]; then kill "$wm" 2>/dev/null || true; fi
    if [[ -n ${parent:-} ]]; then kill "$parent" 2>/dev/null || true; fi
    if (( status )); then cat "$root"/*.log >&2; fi
    rm -rf "$root"
}
trap cleanup EXIT
wait_socket() {
    for _ in {1..100}; do
        if [[ -S $1 ]]; then return 0; fi
        sleep .05
    done
    echo "Missing socket $1" >&2
    return 1
}
has_window() {
    timeout 3 ctl/ctl --json window list | python3 -I -c '
import json, sys
windows = json.load(sys.stdin)["WindowList"]["0"]
raise SystemExit(not any(w["title"] == sys.argv[1] and w["protocol"] == sys.argv[2]
                         and not w["state"]["hidden"] for w in windows))
' "$1" "$2"
}
for scale in 1 2; do
    weston --backend=headless --renderer=pixman --shell=kiosk-shell.so \
        --width=1200 --height=800 --scale="$scale" --socket=qa-parent --idle-time=0 \
        >"$root/parent.log" 2>&1 &
    parent=$!
    wait_socket "$root/qa-parent"
    XDG_SESSION_TYPE=tty WAYLAND_DISPLAY=qa-parent instantwm/instantwm --backend nested >"$root/wm.log" 2>&1 &
    wm=$!
    wait_socket "$INSTANTWM_SOCKET"
    # instantWM's inner compositor socket is auto-assigned in XDG_RUNTIME_DIR;
    # INSTANTWM_SOCKET is the separate JSON IPC socket.
    iwm_display=
    for candidate in "$XDG_RUNTIME_DIR"/wayland-*; do
        if [[ -S $candidate ]]; then iwm_display=$(basename "$candidate"); break; fi
    done
    test -n "$iwm_display"
    WAYLAND_DISPLAY=$iwm_display timeout 10 python3 -I scripts/check_wayland_disconnect.py
    timeout 5 ctl/ctl status >/dev/null
    timeout 5 ctl/ctl --json monitor list | python3 -I -c '
import json, sys
scale = int(sys.argv[1])
monitor, = json.load(sys.stdin)["MonitorList"]["0"]
size = monitor["width"], monitor["height"]
assert size == (1200 // scale, 800 // scale), size
print(f"Weston scale {scale} reported {size}")
' "$scale"
    if [[ $scale == 1 ]]; then
        timeout 10 ctl/ctl spawn xterm
        seen=0
        for _ in {1..80}; do
            if has_window xterm xwayland; then
                seen=1
                break
            fi
            sleep .1
        done
        test "$seen" == 1
        sleep 1
        WAYLAND_DISPLAY=$iwm_display timeout 5 "$root/capture" "$root/before.ppm"
        timeout 5 ctl/ctl tag view 2
        sleep 1
        WAYLAND_DISPLAY=$iwm_display timeout 5 "$root/capture" "$root/hidden.ppm"
        timeout 5 ctl/ctl tag view 1
        sleep 1
        WAYLAND_DISPLAY=$iwm_display timeout 5 "$root/capture" "$root/restored.ppm"
        python3 -I - "$root" <<'PY'
import os, sys
from PIL import Image
root = sys.argv[1]
def content(name):
    im = Image.open(os.path.join(root, name + '.ppm')).convert('RGB')
    w, h = im.size
    p = im.load()
    count = 0
    for y in range(40, h - 40, 6):
        for x in range(20, w - 20, 6):
            r, g, b = p[x, y]
            if abs(r - 23) + abs(g - 26) + abs(b - 33) > 45:
                count += 1
    return count
before, hidden, restored = (content(n) for n in ('before', 'hidden', 'restored'))
print(f"nested tag visibility pixels: before={before} hidden={hidden} restored={restored}")
assert before > 100, before
assert hidden < before * 0.1, (hidden, before)
assert restored > before * 0.5, (restored, before)
PY
        # Exercise GLFW's real Wayland EGL bootstrap. Isolate single-instance
        # discovery so an existing desktop Kitty cannot satisfy this check.
        if command -v kitty >/dev/null; then
            WAYLAND_DISPLAY=$iwm_display XDG_SESSION_TYPE=wayland \
                timeout 12 kitty --single-instance --instance-group "instantwm-$$" \
                --config NONE -o linux_display_server=wayland --title instantwm-egl-probe \
                sh -c 'touch "$HOME/kitty.ready"; while [ ! -e "$HOME/kitty.done" ]; do sleep .1; done' \
                >"$root/kitty.log" 2>&1 &
            probe=$!
            seen=0
            for _ in {1..80}; do
                if [[ -f $root/kitty.ready ]] && has_window instantwm-egl-probe wayland; then
                    seen=1
                    break
                fi
                kill -0 "$probe" 2>/dev/null || break
                sleep .1
            done
            touch "$root/kitty.done"
            wait "$probe"
            probe=
            test "$seen" == 1
            echo "Kitty mapped a Wayland EGL window and started its child"
        else
            echo "SKIP: Kitty is unavailable" >&2
        fi
        # Exercise the actual launcher when instantmenu is installed. A
        # layer may draw but still time out waiting for wl_keyboard.enter.
        # Only send an inert choice, never invoke a shutdown action.
        if command -v instantmenu >/dev/null; then
            cat >"$root/menu-probe" <<'PROBE'
#!/usr/bin/env bash
printf '%s %s\n' "$XDG_SESSION_TYPE" "$WAYLAND_DISPLAY" >"$HOME/menu.env"
printf 'Menu probe\n' | WAYLAND_DEBUG=1 timeout 6 instantmenu \
    --lines 10 --position top-left --animation-length 0 2>"$HOME/menu.log"
PROBE
            chmod +x "$root/menu-probe"
            timeout 5 ctl/ctl spawn "$root/menu-probe"
            for _ in {1..100}; do
                if grep -Eq 'wl_keyboard.*[.]enter' "$root/menu.log" 2>/dev/null; then break; fi
                sleep .05
            done
            grep -Fx "wayland $iwm_display" "$root/menu.env"
            grep -q 'get_layer_surface' "$root/menu.log"
            grep -Eq 'wl_keyboard.*[.]enter' "$root/menu.log"
            echo "instantmenu acquired layer keyboard focus"
        else
            echo "SKIP: instantmenu is unavailable" >&2
        fi
    fi
    kill "$parent"
    wait "$parent" || true
    parent=
    timeout 5 tail --pid="$wm" -f /dev/null
    wait "$wm"
    wm=
    test ! -S "$INSTANTWM_SOCKET"
done
