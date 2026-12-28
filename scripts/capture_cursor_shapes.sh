#!/usr/bin/env bash
# capture_cursor_shapes.sh - empirical screenshot heuristic for instantWM Blood's
# nine-shape floating-resize cursor on the nested Wayland backend.
#
# Rig: Xvfb (parent X11) -> weston --backend=x11 --shell=kiosk-shell ->
#      instantwm --backend nested -> weston-flower (inner Wayland client).
#
# The floating window is moved to (200,150,560,360) via IPC, then the pointer
# is sampled at the interior and at eight points 10 px outside each side and
# corner (inside the 30 px floating resize band).  Every sample is a parent
# Xvfb root screenshot; a 64x64 crop around the pointer is extracted and
# compared against a cursor-free reference crop to isolate the cursor bitmap.
#
# Usage:
#   WM_BIN=/path/to/instantwm ./capture_cursor_shapes.sh [--wm-bin PATH] [--out DIR]
#
# Requirements: Xvfb, weston (with kiosk-shell.so), xdotool, ImageMagick
# (import/convert), python3 with Pillow+numpy, weston-flower.
# Temp files use $TMPDIR (defaults to <repo>/.tmp).

set -euo pipefail

BASE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export TMPDIR="${TMPDIR:-/tmp}"
mkdir -p "$TMPDIR"

WM_BIN="${WM_BIN:-$BASE/../instantwm/instantwm}"
OUT="${OUT_DIR:-$BASE/cursor-out}"
CLIENT_BIN="${CLIENT_BIN:-weston-flower}"
SCREEN_W=1280
SCREEN_H=800
WIN_X=200
WIN_Y=150
WIN_W=560
WIN_H=360
BAND_OFFSET=10
CROP=64
SETTLE=0.45

usage() {
    sed -n '2,23p' "$0" | sed 's/^# \{0,1\}//'
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --wm-bin) WM_BIN="$2"; shift 2 ;;
        --out) OUT="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "capture_cursor_shapes.sh: unknown argument: $1" >&2; exit 2 ;;
    esac
done

if [ ! -x "$WM_BIN" ]; then
    echo "capture_cursor_shapes.sh: WM_BIN is not executable: $WM_BIN" >&2
    exit 2
fi
for cmd in Xvfb weston xdotool import convert python3 setsid; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "capture_cursor_shapes.sh: missing required command: $cmd" >&2
        exit 2
    fi
done
if ! command -v "$CLIENT_BIN" >/dev/null 2>&1; then
    echo "capture_cursor_shapes.sh: missing client binary: $CLIENT_BIN" >&2
    exit 2
fi
if [ ! -f /usr/lib/x86_64-linux-gnu/weston/kiosk-shell.so ] && \
   [ ! -f /usr/lib64/weston/kiosk-shell.so ] && \
   [ ! -f /usr/lib/weston/kiosk-shell.so ]; then
    echo "capture_cursor_shapes.sh: warning: weston kiosk-shell.so not found in usual paths" >&2
fi

rm -rf "$OUT"
mkdir -p "$OUT/shots" "$OUT/crops" "$OUT/logs" "$OUT/runtime" "$OUT/home" "$OUT/config"
chmod 700 "$OUT/runtime"
RT="$OUT/runtime"

PIDS=()
LAST_PID=""
WM_PID=""
cleanup() {
    local rc=$?
    trap - EXIT INT TERM
    if [ "${#PIDS[@]}" -gt 0 ]; then
        for ((i=${#PIDS[@]}-1; i>=0; i--)); do
            pid="${PIDS[$i]}"
            kill -TERM -- "-$pid" 2>/dev/null || kill -TERM "$pid" 2>/dev/null || true
        done
        sleep 0.4
        for ((i=${#PIDS[@]}-1; i>=0; i--)); do
            pid="${PIDS[$i]}"
            kill -KILL -- "-$pid" 2>/dev/null || kill -KILL "$pid" 2>/dev/null || true
        done
        wait 2>/dev/null || true
    fi
    # instantwm's inner XWayland reservation writes /tmp/.X<n>-lock with the
    # WM pid and binds /tmp/.X11-unix/X<n> at startup even when XWayland is
    # never started; remove that reservation if it belongs to our WM.
    if [ -n "${WM_PID:-}" ]; then
        for lf in /tmp/.X*-lock; do
            [ -f "$lf" ] || continue
            owner="$(tr -d ' \n' < "$lf" 2>/dev/null || true)"
            if [ "$owner" = "$WM_PID" ]; then
                n="${lf#/tmp/.X}"
                n="${n%-lock}"
                rm -f "$lf" "/tmp/.X11-unix/X$n" 2>/dev/null || true
            fi
        done
    fi
    rm -f "$OUT/iwm.sock" 2>/dev/null || true
    rm -rf "$RT"
    exit "$rc"
}
trap cleanup EXIT INT TERM

die() {
    echo "capture_cursor_shapes.sh: $*" >&2
    for log in "$OUT"/logs/*.log; do
        [ -f "$log" ] || continue
        echo "--- $log (tail) ---" >&2
        tail -20 "$log" >&2 || true
    done
    exit 1
}

start_bg() {
    # start_bg NAME LOGFILE CMD [ARGS...]
    local name="$1" log="$2"
    shift 2
    setsid env TMPDIR="$TMPDIR" "$@" >"$log" 2>&1 &
    LAST_PID=$!
    PIDS+=("$LAST_PID")
    printf '%s\n' "$LAST_PID" > "$OUT/logs/$name.pid"
}

wait_for_socket() {
    local path="$1" tries="${2:-80}" i
    for ((i=0; i<tries; i++)); do
        [ -S "$path" ] && return 0
        sleep 0.1
    done
    return 1
}

# --- IPC helper ------------------------------------------------------------
cat > "$OUT/ipc_tool.py" <<'PY'
#!/usr/bin/env python3
"""Minimal instantwmctl JSON IPC client for capture_cursor_shapes.sh."""
import json
import os
import socket
import sys
import time

SOCK = os.environ["IPC_SOCK"]


def call(cmd):
    req = {"version": "0.1.0", "ignore_version": True, "command": cmd}
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5.0)
    s.connect(SOCK)
    s.sendall((json.dumps(req) + "\n").encode())
    s.shutdown(socket.SHUT_WR)
    chunks = []
    while True:
        b = s.recv(65536)
        if not b:
            break
        chunks.append(b)
    s.close()
    text = b"".join(chunks).decode()
    if not text.strip():
        return None
    return json.loads(text)


def err_text(resp):
    if isinstance(resp, dict) and "Err" in resp:
        v = resp["Err"]
        if isinstance(v, dict):
            return str(v.get("0", v))
        return str(v)
    return None


def require_ok(resp, what):
    e = err_text(resp)
    if e is not None:
        raise SystemExit(f"{what} failed: {e}")
    if resp != "Ok":
        raise SystemExit(f"{what} unexpected response: {resp!r}")


def windows():
    r = call({"Window": {"0": {"List": {"window_id": None}}}})
    e = err_text(r)
    if e is not None:
        raise SystemExit(f"window list failed: {e}")
    if not isinstance(r, dict) or "WindowList" not in r:
        raise SystemExit(f"window list unexpected response: {r!r}")
    return r["WindowList"]["0"]


def find_window(wid):
    for w in windows():
        if w.get("id") == wid:
            return w
    return None


def cmd_status():
    r = call("Status")
    e = err_text(r)
    if e is not None:
        raise SystemExit(f"status failed: {e}")
    st = r["Status"]["0"] if isinstance(r, dict) and "Status" in r else None
    if not st or not st.get("running"):
        raise SystemExit(f"status not running: {r!r}")
    print(json.dumps(st))


def cmd_windows():
    print(json.dumps(windows()))


def cmd_wait_window(timeout):
    deadline = time.time() + float(timeout)
    while time.time() < deadline:
        try:
            ws = windows()
        except (OSError, socket.timeout):
            ws = []
        if ws:
            print(json.dumps(ws[0]))
            return
        time.sleep(0.15)
    raise SystemExit("timed out waiting for a managed client window")


def cmd_toggle(wid):
    r = call({"RunAction": {"name": "toggle_floating", "args": []}})
    require_ok(r, "toggle_floating")
    deadline = time.time() + 5.0
    while time.time() < deadline:
        w = find_window(wid)
        if w and w.get("state", {}).get("placement") == "floating":
            print(json.dumps(w))
            return
        time.sleep(0.1)
    raise SystemExit(f"window {wid} did not enter floating placement: {find_window(wid)!r}")


def cmd_resize(wid, x, y, width, height):
    r = call({"Window": {"0": {"Resize": {
        "window_id": wid, "monitor": None,
        "x": x, "y": y, "width": width, "height": height,
    }}}})
    require_ok(r, "window resize")
    want = {"x": x, "y": y, "w": width, "h": height}
    deadline = time.time() + 5.0
    while time.time() < deadline:
        w = find_window(wid)
        if w and w.get("geometry") == want:
            print(json.dumps(w))
            return
        time.sleep(0.1)
    raise SystemExit(f"window {wid} did not reach geometry {want}: {find_window(wid)!r}")


def main():
    if len(sys.argv) < 2:
        raise SystemExit("usage: ipc_tool.py status|windows|wait-window TIMEOUT|toggle ID|resize ID X Y W H")
    op = sys.argv[1]
    if op == "status":
        cmd_status()
    elif op == "windows":
        cmd_windows()
    elif op == "wait-window":
        cmd_wait_window(sys.argv[2])
    elif op == "toggle":
        cmd_toggle(int(sys.argv[2]))
    elif op == "resize":
        cmd_resize(int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]),
                   int(sys.argv[5]), int(sys.argv[6]))
    else:
        raise SystemExit(f"unknown op: {op}")


if __name__ == "__main__":
    main()
PY
export IPC_SOCK="$OUT/iwm.sock"

# --- parent Xvfb + weston ------------------------------------------------
DISP_NUM=""
for n in $(seq 90 130); do
    if [ ! -e "/tmp/.X11-unix/X$n" ] && [ ! -e "/tmp/.X$n-lock" ]; then
        DISP_NUM="$n"
        break
    fi
done
[ -n "$DISP_NUM" ] || die "no free X display in :90..:130"
DISP=":$DISP_NUM"
export DISPLAY="$DISP"

start_bg xvfb "$OUT/logs/xvfb.log" Xvfb "$DISP" -screen 0 "${SCREEN_W}x${SCREEN_H}x24" -nolisten tcp
XVFB_PID=$LAST_PID
ok=0
for i in $(seq 1 80); do
    if DISPLAY="$DISP" xdotool getdisplaygeometry >/dev/null 2>&1; then ok=1; break; fi
    sleep 0.1
done
[ "$ok" = 1 ] || die "Xvfb $DISP did not become ready (pid $XVFB_PID)"
GEOM="$(DISPLAY="$DISP" xdotool getdisplaygeometry)"
[ "$GEOM" = "$SCREEN_W $SCREEN_H" ] || die "unexpected Xvfb geometry: $GEOM"

WSOCK="shotcheck-wl-${DISP_NUM}-$$"
start_bg weston "$OUT/logs/weston.log" \
    env DISPLAY="$DISP" XDG_RUNTIME_DIR="$RT" XDG_CONFIG_HOME="$OUT/config" \
        WAYLAND_DISPLAY= TMPDIR="$TMPDIR" \
        weston --backend=x11 --shell=kiosk-shell.so --socket="$WSOCK" \
               --width="$SCREEN_W" --height="$SCREEN_H" --idle-time=0
WESTON_PID=$LAST_PID
wait_for_socket "$RT/$WSOCK" 100 || die "weston socket did not appear (pid $WESTON_PID)"
kill -0 "$WESTON_PID" 2>/dev/null || die "weston exited early"
sleep 0.3

# Verify weston's X11 host window covers the whole Xvfb screen at (0,0), so
# nested WM coordinates map 1:1 to parent screenshot pixels.
DISPLAY="$DISP" xwininfo -root -tree > "$OUT/logs/xwininfo_weston.txt" 2>&1 || true
if ! grep -Eq "${SCREEN_W}x${SCREEN_H}\+0\+0" "$OUT/logs/xwininfo_weston.txt"; then
    die "weston X11 output window is not ${SCREEN_W}x${SCREEN_H}+0+0 (see logs/xwininfo_weston.txt)"
fi

# --- instantwm nested + inner client ------------------------------------
start_bg wm "$OUT/logs/wm.log" \
    env DISPLAY="$DISP" XDG_RUNTIME_DIR="$RT" WAYLAND_DISPLAY="$WSOCK" \
        INSTANTWM_AUTOSTART=0 XDG_CONFIG_HOME="$OUT/config" \
        INSTANTWM_SOCKET="$OUT/iwm.sock" INSTANTWM_SOCKET_BIND="$OUT/iwm.sock" \
        HOME="$OUT/home" TMPDIR="$TMPDIR" \
        "$WM_BIN" --backend nested
WM_PID=$LAST_PID
sock=
for _ in $(seq 1 100); do
    sock=$(find "$RT" -maxdepth 1 -type s -name 'wayland-*' | head -1)
    [ -n "$sock" ] && break
    sleep 0.1
done
[ -n "$sock" ] || die "inner instantwm Wayland socket did not appear (pid $WM_PID)"
INNER_SOCKET=$(basename "$sock")
wait_for_socket "$OUT/iwm.sock" 100 || die "instantwm IPC socket did not appear (pid $WM_PID)"
kill -0 "$WM_PID" 2>/dev/null || die "instantwm exited early"

ok=0
for i in $(seq 1 50); do
    if python3 "$OUT/ipc_tool.py" status >/dev/null 2>"$OUT/logs/ipc_status.err"; then ok=1; break; fi
    sleep 0.1
done
[ "$ok" = 1 ] || die "instantwm IPC status did not answer"
python3 "$OUT/ipc_tool.py" status > "$OUT/logs/wm_status.json"

# Launch a static non-text Wayland client in the inner compositor.  It never
# requests a text cursor via wp_cursor_shape_v1, so the pointer bitmap around
# and inside the window is owned by instantwm's hover-offer cursor.
start_bg client "$OUT/logs/client.log" \
    env -u DISPLAY XDG_RUNTIME_DIR="$RT" WAYLAND_DISPLAY="$INNER_SOCKET" \
        HOME="$OUT/home" TMPDIR="$TMPDIR" "$CLIENT_BIN"
CLIENT_PID=$LAST_PID

WIN_JSON="$(python3 "$OUT/ipc_tool.py" wait-window 20)" || die "inner client window did not appear"
WIN_ID="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["id"])' "$WIN_JSON")"
python3 "$OUT/ipc_tool.py" toggle "$WIN_ID" > "$OUT/logs/window_floating.json" || die "toggle_floating failed for window $WIN_ID"
python3 "$OUT/ipc_tool.py" resize "$WIN_ID" "$WIN_X" "$WIN_Y" "$WIN_W" "$WIN_H" \
    > "$OUT/logs/window_resized.json" || die "window resize failed for window $WIN_ID"
kill -0 "$CLIENT_PID" 2>/dev/null || die "client exited after toggling floating"
sleep 0.5

# --- pointer sampling ----------------------------------------------------
CX=$((WIN_X + WIN_W / 2))
CY=$((WIN_Y + WIN_H / 2))
REF_X=$((SCREEN_W - 20))
REF_Y=$((SCREEN_H - 20))

POS_NAMES=(N NE E SE S SW W NW center)
declare -A POS_X POS_Y
POS_X[N]=$CX; POS_Y[N]=$((WIN_Y - BAND_OFFSET))
POS_X[NE]=$((WIN_X + WIN_W + BAND_OFFSET)); POS_Y[NE]=$((WIN_Y - BAND_OFFSET))
POS_X[E]=$((WIN_X + WIN_W + BAND_OFFSET)); POS_Y[E]=$CY
POS_X[SE]=$((WIN_X + WIN_W + BAND_OFFSET)); POS_Y[SE]=$((WIN_Y + WIN_H + BAND_OFFSET))
POS_X[S]=$CX; POS_Y[S]=$((WIN_Y + WIN_H + BAND_OFFSET))
POS_X[SW]=$((WIN_X - BAND_OFFSET)); POS_Y[SW]=$((WIN_Y + WIN_H + BAND_OFFSET))
POS_X[W]=$((WIN_X - BAND_OFFSET)); POS_Y[W]=$CY
POS_X[NW]=$((WIN_X - BAND_OFFSET)); POS_Y[NW]=$((WIN_Y - BAND_OFFSET))
POS_X[center]=$CX; POS_Y[center]=$CY

: > "$OUT/positions.tsv"
for name in "${POS_NAMES[@]}"; do
    printf '%s\t%s\t%s\n' "$name" "${POS_X[$name]}" "${POS_Y[$name]}" >> "$OUT/positions.tsv"
done
printf 'ref\t%s\t%s\n' "$REF_X" "$REF_Y" > "$OUT/ref_pos.tsv"

# Still reference with the pointer parked away from every sampled crop and
# from the floating window (desktop corner): all crops are 64x64 around
# positions far from (REF_X,REF_Y), so it supplies each crop's background.
DISPLAY="$DISP" xdotool mousemove "$REF_X" "$REF_Y"
sleep "$SETTLE"
DISPLAY="$DISP" import -window root "$OUT/shots/ref_far.png"
printf 'pointer %s %s\n' "$REF_X" "$REF_Y" > "$OUT/logs/pointer_moves.txt"

for name in "${POS_NAMES[@]}"; do
    x="${POS_X[$name]}"
    y="${POS_Y[$name]}"
    DISPLAY="$DISP" xdotool mousemove "$x" "$y"
    sleep "$SETTLE"
    DISPLAY="$DISP" import -window root "$OUT/shots/shot_${name}.png"
    convert "$OUT/shots/shot_${name}.png" \
        -crop "${CROP}x${CROP}+$((x - CROP / 2))+$((y - CROP / 2))" +repage \
        "$OUT/crops/${name}.png"
    printf '%-6s %s %s\n' "$name" "$x" "$y" >> "$OUT/logs/pointer_moves.txt"
done

# --- heuristic analysis --------------------------------------------------
cat > "$OUT/analyze.py" <<'PY'
#!/usr/bin/env python3
"""Pixel/cursor heuristic over the screenshots captured by capture_cursor_shapes.sh."""
import hashlib
import itertools
import json
import os
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

OUT = sys.argv[1]
WIN_X, WIN_Y, WIN_W, WIN_H = (int(v) for v in sys.argv[2:6])
CROP = 64
MIN_DISTINCT = 9


def md5_bytes(b):
    return hashlib.md5(b).hexdigest()


def load_rgb(path):
    return np.asarray(Image.open(path).convert("RGB"))


def load_positions():
    pos = []
    with open(os.path.join(OUT, "positions.tsv")) as fh:
        for line in fh:
            line = line.strip()
            if not line:
                continue
            name, x, y = line.split("\t")
            pos.append((name, int(x), int(y)))
    return pos


def font(size=16):
    for p in (
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
    ):
        if os.path.exists(p):
            try:
                return ImageFont.truetype(p, size)
            except Exception:
                pass
    return ImageFont.load_default()


def main():
    positions = load_positions()
    ref = load_rgb(os.path.join(OUT, "shots", "ref_far.png"))
    ref_h, ref_w = ref.shape[:2]
    metrics = {
        "window_rect": {"x": WIN_X, "y": WIN_Y, "w": WIN_W, "h": WIN_H},
        "crop_size": CROP,
        "screen": {"w": ref_w, "h": ref_h},
        "positions": {},
    }
    failures = []

    # Global reference sanity.
    ref_std = float(ref.astype(np.float64).std())
    ref_var = float(ref.astype(np.float64).var())
    ref_unique = int(len(np.unique(ref.reshape(-1, 3), axis=0)))
    metrics["reference"] = {
        "full_std": round(ref_std, 3),
        "full_variance": round(ref_var, 3),
        "full_unique_colors": ref_unique,
    }
    if ref_std < 10.0 or ref_var < 100.0 or ref_unique < 20:
        failures.append(f"reference screenshot looks blank (std={ref_std:.2f}, var={ref_var:.2f}, unique={ref_unique})")

    crops = {}
    masks = {}
    mask_sigs = {}
    crop_hashes = {}
    cell_imgs = []

    for name, x, y in positions:
        img_path = os.path.join(OUT, "shots", f"shot_{name}.png")
        crop_path = os.path.join(OUT, "crops", f"{name}.png")
        arr = load_rgb(img_path)
        crop = load_rgb(crop_path)
        crops[name] = crop
        cell_imgs.append((name, x, y, crop))

        full_std = float(arr.astype(np.float64).std())
        full_var = float(arr.astype(np.float64).var())
        full_unique = int(len(np.unique(arr.reshape(-1, 3), axis=0)))

        win = arr[WIN_Y:WIN_Y + WIN_H, WIN_X:WIN_X + WIN_W]
        win_std = float(win.astype(np.float64).std())
        vals, counts = np.unique(win.reshape(-1, 3), axis=0, return_counts=True)
        win_unique = int(len(vals))
        modal = float(counts.max() / counts.sum())
        nonmodal = 1.0 - modal

        half = CROP // 2
        y0, y1 = y - half, y + half
        x0, x1 = x - half, x + half
        if y0 < 0 or x0 < 0 or y1 > ref_h or x1 > ref_w:
            failures.append(f"{name}: crop out of bounds")
            continue
        ref_crop = ref[y0:y1, x0:x1]
        mask = np.any(crop != ref_crop, axis=2)
        ys, xs = np.where(mask)
        mask_pixels = int(mask.sum())
        if mask_pixels:
            bbox = [int(xs.min()), int(ys.min()), int(xs.max()), int(ys.max())]
            bbox_w = bbox[2] - bbox[0] + 1
            bbox_h = bbox[3] - bbox[1] + 1
        else:
            bbox = None
            bbox_w = bbox_h = 0

        # Cursor-only patch: keep RGB where the mask differs from reference,
        # black elsewhere.  Its hash identifies the bitmap shape+colors.
        patch = np.zeros_like(crop)
        patch[mask] = crop[mask]
        mask_sig = md5_bytes(patch.tobytes() + bytes([mask_pixels & 0xFF]))
        mask_only_sig = md5_bytes(mask.tobytes())
        crop_md5 = md5_bytes(crop.tobytes())
        masks[name] = mask
        mask_sigs[name] = mask_sig
        crop_hashes[name] = crop_md5

        nonblank = full_std >= 10.0 and full_var >= 100.0 and full_unique >= 20
        window_visible = win_std >= 5.0 and win_unique >= 10 and nonmodal >= 0.01
        cursor_local = (
            40 <= mask_pixels <= 2000
            and 4 <= bbox_w <= 36
            and 4 <= bbox_h <= 36
            and not (bbox_w == CROP or bbox_h == CROP)
        )
        if not nonblank:
            failures.append(f"{name}: screenshot blank (std={full_std:.2f}, var={full_var:.2f}, unique={full_unique})")
        if not window_visible:
            failures.append(f"{name}: window region non-uniform check failed (std={win_std:.2f}, unique={win_unique}, nonmodal={nonmodal:.3f})")
        if not cursor_local:
            failures.append(f"{name}: cursor mask not cursor-sized (px={mask_pixels}, bbox={bbox})")

        metrics["positions"][name] = {
            "x": x, "y": y,
            "full_std": round(full_std, 3),
            "full_variance": round(full_var, 3),
            "full_unique_colors": full_unique,
            "window_std": round(win_std, 3),
            "window_unique_colors": win_unique,
            "window_modal_fraction": round(modal, 4),
            "window_nonmodal_fraction": round(nonmodal, 4),
            "cursor_pixels": mask_pixels,
            "cursor_bbox": bbox,
            "cursor_bbox_wh": [bbox_w, bbox_h],
            "crop_md5": crop_md5,
            "cursor_mask_md5": mask_only_sig,
            "cursor_patch_md5": mask_sig,
            "checks": {
                "nonblank": nonblank,
                "window_visible": window_visible,
                "cursor_local": cursor_local,
            },
        }

    names = [n for n, _, _ in positions]
    unique_crops = len(set(crop_hashes.values()))
    unique_masks = len(set(mask_sigs.values()))
    unique_mask_only = len(set(metrics["positions"][n]["cursor_mask_md5"] for n in names))

    pairwise_mask = {}
    for a, b in itertools.combinations(names, 2):
        d = int(np.logical_xor(masks[a], masks[b]).sum())
        pairwise_mask[f"{a}/{b}"] = d
    pairwise_crop = {}
    for a, b in itertools.combinations(names, 2):
        d = int(np.any(crops[a] != crops[b], axis=2).sum())
        pairwise_crop[f"{a}/{b}"] = d

    min_pair_mask = min(pairwise_mask.values()) if pairwise_mask else 0
    min_pair_crop = min(pairwise_crop.values()) if pairwise_crop else 0
    distinct_crops = unique_crops >= MIN_DISTINCT
    distinct_masks = unique_masks >= MIN_DISTINCT and unique_mask_only >= MIN_DISTINCT and min_pair_mask > 0
    if not distinct_crops:
        failures.append(f"only {unique_crops} distinct crop hashes (need {MIN_DISTINCT})")
    if not distinct_masks:
        failures.append(f"only {unique_masks} distinct cursor patches / {unique_mask_only} masks (need {MIN_DISTINCT}, min_pair_xor={min_pair_mask})")

    metrics["distinct"] = {
        "unique_crop_md5": unique_crops,
        "unique_cursor_patch_md5": unique_masks,
        "unique_cursor_mask_md5": unique_mask_only,
        "min_pairwise_mask_xor_pixels": min_pair_mask,
        "min_pairwise_crop_diff_pixels": min_pair_crop,
        "distinct_crops": distinct_crops,
        "distinct_cursor_bitmaps": distinct_masks,
    }
    metrics["pass"] = len(failures) == 0
    metrics["failures"] = failures
    with open(os.path.join(OUT, "metrics.json"), "w") as fh:
        json.dump(metrics, fh, indent=2)

    # Contact sheet: 3x3 enlarged crops with labels.
    cell = 192
    label_h = 24
    sheet = Image.new("RGB", (3 * cell, 3 * (cell + label_h)), (16, 18, 26))
    draw = ImageDraw.Draw(sheet)
    fnt = font(16)
    for idx, (name, x, y, crop) in enumerate(cell_imgs):
        im = Image.fromarray(crop).resize((cell, cell), Image.NEAREST)
        cx = (idx % 3) * cell
        cy = (idx // 3) * (cell + label_h)
        draw.text((cx + 6, cy + 3), f"{name}  ({x},{y})", fill=(235, 235, 245), font=fnt)
        sheet.paste(im, (cx, cy + label_h))
    sheet.save(os.path.join(OUT, "contact_sheet.png"))

    lines = []
    lines.append(f"positions: {len(names)}  crop={CROP}x{CROP}  window=({WIN_X},{WIN_Y},{WIN_W},{WIN_H})")
    lines.append("name   x,y       full_std full_var unique | win_std nonmodal | cur_px bbox_wh | crop_md5  cursor_patch_md5")
    for name, x, y in positions:
        m = metrics["positions"][name]
        lines.append(
            f"{name:<6} {x:>4},{y:<4} {m['full_std']:>8.2f} {m['full_variance']:>8.1f} {m['full_unique_colors']:>6} | "
            f"{m['window_std']:>7.2f} {m['window_nonmodal_fraction']:>8.4f} | "
            f"{m['cursor_pixels']:>6} {m['cursor_bbox_wh'][0]:>2}x{m['cursor_bbox_wh'][1]:<2} | "
            f"{m['crop_md5'][:10]} {m['cursor_patch_md5'][:12]}"
        )
    lines.append(f"unique crop md5: {unique_crops}/{len(names)}")
    lines.append(f"unique cursor mask md5: {unique_mask_only}/{len(names)}   unique cursor patch md5: {unique_masks}/{len(names)}")
    lines.append(f"min pairwise cursor mask XOR: {min_pair_mask} px   min pairwise crop diff: {min_pair_crop} px")
    lines.append("checks: " + ("PASS" if not failures else "FAIL"))
    for f in failures:
        lines.append(f"  FAIL: {f}")
    summary = "\n".join(lines) + "\n"
    with open(os.path.join(OUT, "summary.txt"), "w") as fh:
        fh.write(summary)
    sys.stdout.write(summary)
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
PY

python3 "$OUT/analyze.py" "$OUT" "$WIN_X" "$WIN_Y" "$WIN_W" "$WIN_H"
