# Scripts and verification harnesses

Helpers for building, static checks, isolated tests, screenshot analysis,
benchmarks and agent worktrees.

```
scripts/install.sh [release|debug]          # build + install binaries, sessions, portal config
scripts/test.sh vm|native|integration|nested # isolated Blood suites, accepts -k and test paths
scripts/check_static.py                     # one-shot static drift/conformance/generated checks
scripts/check_test_boundaries.py            # integration tags and model coverage
scripts/test_boundaries_test.py             # self-tests for the boundary guard
scripts/check_package_layout.py             # test clients/test hooks stay out of production
scripts/package_layout_test.py              # self-tests for the package layout guard
scripts/check_backend_conformance.py        # machine-checked Backend service matrix
scripts/check_wayland_protocols.py          # protocol descriptors + Blood global versions
scripts/check_x11_offsets.py                # WmHost raw offsets vs x11_host.h asserts
scripts/check_docs_paths.py                 # live doc links and moved-doc-path drift
scripts/check_test_isolation.sh             # sandbox probe for the test runner
scripts/check_wayland_disconnect.py         # nested peer-disconnect regression probe
scripts/generate_host_fields.py [--check]   # generated Wayland host accessors/offsets and host mirrors
scripts/generate_wmwl_state.py [--check]    # generated host state slots
scripts/generate_wayland_events.py [--check]# generated v1 event senders
scripts/generate_keysym_lookup.py [--check] # derived keysym lookup
scripts/audit_native.py                     # tracked C/Blood inventory and unsafe count
scripts/capture_scenarios.sh [OUTDIR]       # run the WM, capture scenarios on Xvfb
scripts/analyze_screenshots.py OUTDIR       # check captures, non-zero on FAIL
scripts/capture_cursor_shapes.sh            # nested-session nine-cursor check
scripts/check_nested_scale.sh               # move nested WM across headless Sway outputs
scripts/check_nested_session.sh             # nested Weston/Wayland protocol + Kitty EGL gate
scripts/check_randr_resize.sh               # switch Xvfb modes and verify monitor geometry
scripts/check_floating_focus.sh             # Xvfb focus check with overlapping xterms
scripts/bench-builds.sh                     # compilation-time benchmark vs Rust
scripts/bench-iteration.sh                  # edit/test iteration benchmark
scripts/bench-runtime.sh                    # runtime benchmark + optional regression gate
scripts/ffi-profile.sh                      # FFI/host-field/strace/perf call-count report
scripts/ffi-cc.sh                           # compiler wrapper enabling -DWM_FFI_COUNT
scripts/ffi-count.c                         # LD_PRELOAD shared-library FFI call counter
scripts/agent_worktree.sh                   # per-agent git worktrees
scripts/instantwm-debug.sh                  # debug DRM session launcher (logs to ~/.instantwm.log)
scripts/instantwm-session                   # systemd session target + activation environment helper
scripts/startinstantos                      # restart-supervising X11 session entry
scripts/startinstantwm                      # Wayland/DRM session entry
scripts/with_test_bus.sh                    # private D-Bus wrapper for display harnesses
scripts/with_test_x11.sh                    # private Xvfb/RandR wrapper for display harnesses
scripts/test-bus.conf                       # private D-Bus configuration
scripts/nested_capture.c                    # screencopy probe built by check_nested_session.sh
scripts/adversarial/README.md               # adversarial X11 client harness notes
```

`install.sh` (also `just install` / `just install-debug`) builds the release
or debug binaries and installs `instantwm`, `instantwmctl`, the X11/Wayland
session files, portal routing and `instantwm-session.target`. It uses
`install` so replacing a running instantWM does not fail with `ETXTBSY`.

`check_nested_scale.sh` needs Sway, swaymsg and the release WM and ctl
binaries. It starts a private headless parent with two outputs of equal
logical size. It checks the nested workspace through IPC after each move,
scale change and output disable/enable. A window spanning both outputs
uses the larger scale. The script also checks shutdown on parent exit.

`check_nested_session.sh` builds `scripts/nested_capture.c` against the inner
Wayland compositor's `zwlr_screencopy_manager_v1`, spawns `xterm` via `ctl`, and
asserts that switching to an empty tag removes its pixels from the composed
scene and switching back restores them. If `instantmenu` is installed, the
script launches an inert choice through the WM and checks the session
environment, layer-shell request and keyboard enter event. It also launches
Kitty when installed and checks that a Wayland EGL window maps.
`check_backend_conformance.py` checks [the Backend conformance matrix](../docs/BACKEND-CONFORMANCE.md)
against `pub service Backend` and the production layers.

`ffi-profile.sh` builds `bench/ffi_workload.blood` with `-DWM_FFI_COUNT`
and runs its bar, x11, cursor and GPU workloads with an `LD_PRELOAD` counter,
generated host-field counters, `strace -c` file syscalls and `perf stat`
hardware counters. The `gpu`/`gpu_retained` passes also enforce cursor
damage, draw-call, upload/readback and synchronization budgets. Use
`--save FILE` to record the setup-subtracted operation deltas and
`--check FILE` to fail when a deterministic FFI/field/syscall count grows.

`capture_cursor_shapes.sh` runs the nested Wayland backend under
Xvfb + weston with one floating window, moves the pointer over the interior
and the eight resize-band directions, and checks that nine distinct cursor
bitmaps appear (crops + metrics land in `scripts/cursor-out/`).

## Parallel agent worktrees

```
scripts/agent_worktree.sh new NAME [BASE]   # worktree + branch wt/NAME
scripts/agent_worktree.sh rm NAME [--force] # remove worktree; keep unmerged branch unless --force
scripts/agent_worktree.sh list
```

The helper creates linked checkouts under `../.worktrees/NAME` by default.
Blood keeps workspace stores and package receipts in the user cache
(`${XDG_CACHE_HOME:-$HOME/.cache}/blood`), so a linked checkout needs no
`.blood` directory, `BLOOD_DB`, or checkout marker. Run the normal commands
from the worktree root:

```sh
just check
scripts/test.sh vm services/portal_prompt.blood
blood test --engine vm services/portal_prompt.blood
```

`scripts/test.sh` uses that cache by default. Passing `BLOOD_DB=/absolute/path`
selects an explicit store and updates its checkout marker; avoid concurrent
runs against one explicit store. Do not set `BLOOD_DB` to a `.blood` directory
inside another checkout: raw `blood` commands reject caches inside another
checkout, and `--db` then checks that other checkout unless its marker points
back to the worktree.

If the default cache is on a small filesystem, relocate raw `blood` runs with
`BLOOD_CACHE_DIR=/path/cache` (mode 700) and run `blood pkg fetch --offline`
once so the fresh cache has `package.lock` provenance receipts, or point
`BLOOD_PKG_CACHE` at an existing package cache. Use `BLOOD_CC` to choose an
installed compiler and `TMPDIR` for extra scratch space.

`OUTDIR` defaults to `/tmp/instantwm-scenarios`.

## Requirements

- `Xvfb`, `xdotool`, `xwininfo`, `xprop`, `xdpyinfo`, `python3`
- `weston`, `weston-flower`, `numpy`, `clang-19` (or `BLOOD_CC`) for the
  nested/cursor/benchmark harnesses
- ImageMagick `import`/`convert`
- `python3` with PIL (`apt install python3-pil`) for the analyzer
- the X clients the scenarios launch: `xclock`, `xterm`, `gtk3-demo`,
  `kitty` (optional: skipped when it does not map), `xmessage`, `instantmenu`
  (optional: the menu scenario is skipped when it is missing)

Missing primary clients are substituted by another installed X client where
possible (e.g. `xmessage` for `xclock`); the CSD-borderless coverage from
`gtk3-demo` is only present when `gtk3-demo` itself is installed.

## Capturing

Build the WM first (from a clean snapshot of the commit you want to test):

```sh
cd instantwm && blood build instantwm.main --release
cd .. && scripts/capture_scenarios.sh
```

Each scenario runs in a fresh WM session on one shared `Xvfb`
(1600x900x24) and writes its own directory:

```
OUTDIR/<scenario>/
  screen.png            import -window root
  root-children.txt     xwininfo -root -children (stacking order)
  windows/<id>.xwininfo geometry, border width, map state per top level
  windows/<id>.props    WM_CLASS / WM_NAME / _MOTIF_WM_HINTS
  windows/<id>.state    placement (tiling/floating) and focus from WM IPC
  meta.txt              expectations read by the analyzer
  wm.log, clients.log   process output
```

Scenarios:

| name | what it exercises | expected visible | expected border |
|---|---|---:|---:|
| `tiling_1` | one tiled client | 1 | 0 (single tile strips the border) |
| `tiling_2` | xclock + xterm | 2 | 3 |
| `tiling_3` | + gtk3-demo | 3 | 3 (gtk3-demo CSD is borderless: 0) |
| `tiling_4` | + kitty (or xeyes when kitty does not map) | 4 | 3 (gtk3-demo CSD is borderless: 0) |
| `floating` | toggle xterm floating (`Super+Shift+Space`), center it, xmessage dialog, refocus the floating window | 4 | 3 (gtk3-demo CSD is borderless: 0) |
| `tags` | `Super+2`, then two clients on the second tag (xclock stays parked off-screen) | 2 | 3 |
| `overview` | `Super+E` (cards keep unscaled size and may extend off-screen/overlap) | 2 | 3 |
| `menu` | `layout_menu` IPC action opens the real `instantmenu` chooser (skipped without instantmenu) | 2 | 3 |

Everything is torn down by PID / process group; the script never kills
processes by name. Environment knobs: `INSTANTWM_BIN`, `SCENARIOS`,
`SCREEN_W`, `SCREEN_H`, `WAIT_TIMEOUT`, `SETTLE`.

Key chords are sent with the modifier press spaced out from the key press and
retried until the visible layout changes: xdotool's default zero-delay chord
is racy under XTEST and a key grab can silently miss it. Focus setup uses the
WM's IPC `Window.Focus` command (a raw `XSetInputFocus` is intentionally
rejected by the WM's focus-stealing guard). Each session binds a private
`INSTANTWM_SOCKET_BIND` inside its capture directory so it cannot collide
with another running WM.

## Analysis

`analyze_screenshots.py` reads a scenario directory (or a parent of several)
and checks:

- `bar_presence` - exactly one override-redirect bar window,
  `1600x33` at `y=0`
- `bar_text` - the bar crop has > 100 unique colours and an antialiased
  light-on-dark cluster (catches an empty/undrawn bar)
- `window_count` - mapped on-screen managed clients == `meta.txt` expectation.
  Tag-hidden windows stay mapped but parked at `x = -2 * outer_width`; those
  are reported separately and not counted as visible.
- `border_width` - every mapped client's border equals the expected width.
  Clients whose `_MOTIF_WM_HINTS` request decorations=0 (GTK CSD, e.g.
  gtk3-demo) expect 0 instead of the config default.
- `border_color` - for borders >= 2, at least 50 % of the visible ring
  pixels are the focus-aware colour for the captured state, on all four sides:
  `0x313244` (normal, unfocused tiled or floating), `0x89B4FA` (tile_focus,
  focused tiled), `0xA6E3A1` (float_focus, focused floating). Ring pixels
  covered by a window stacked above (or off-screen) are not judged.
- `tiling_overlap` - tiling scenarios only: visible outer rects do not overlap
- `work_area` - tiling scenarios only: visible outer rects stay inside the
  screen minus the bar
- `tiling_fill` - tiling scenarios only: the union of visible outer rects
  covers the entire work area (catches gaps as well as overcommit)
- `menu_present` / `menu_text` - menu scenarios: the override-redirect
  `instantmenu` chooser is mapped in-screen below the bar and has a non-blank
  antialiased text crop

The `overview` scenario has `tiling=0`: overview cards preserve their unscaled
sizes and intentionally overlap or extend off-screen, so only the bar,
window-count and border checks apply there.

Geometry follows the X convention that `xwininfo` reports: `x, y` is the
outer upper-left corner (the border is drawn inside it) and `Width/Height`
is the content size, so `outer = (x, y, w + 2b, h + 2b)`.

```
$ scripts/analyze_screenshots.py /tmp/instantwm-scenarios
...
TOTAL: 77 checks, 77 PASS, 0 FAIL
```

Exit status is 1 when any check fails, so it plugs into CI directly.

## Notes

- A client can change its own border pixel at any time (`ChangeWindowAttributes`
  is not redirectable). `xeyes`, for example, resets its border to black after
  the WM sets it; that is client behaviour, not a WM bug, so the scenarios use
  other clients.
- The overview cards are only as good as the current overview layout; the
  harness reports what is actually on screen, ugly or not, and skips the
  tiling fill/overlap/work-area checks because overview cards may overlap and
  extend off-screen by design.
- Hidden-tag windows stay mapped on X11 (Rust visibility parking): the capture
  helper excludes them from visible waits/counts and the analyzer reports how
  many were parked off-screen instead of silently dropping them.

### Wayland wire checks

Run `scripts/check_wayland_protocols.py` with a C compiler, Wayland development
files and the system wayland-protocols XML installed. The nested session gate
runs it automatically. It links the bundled protocol tables into a temporary
probe and compares opcode order, names, since versions, nullability, argument
types and object interfaces through each implemented version. It also checks
literal global versions. The DMA-BUF version is selected dynamically and
covered by Blood tests.

The checker prefers system XML over bundled XML. For extensions without
either, `wayland-wire.json` stores the output of `schema(interface, version)`
from wlr-protocols in wayland-protocols-wlr 0.3.12, virtual-keyboard in
wayland-protocols-misc 0.3.12 and Mesa's
`src/egl/wayland/wayland-drm/wayland-drm.xml`. Pass directories of upstream
XML as additional arguments to override the references and check a refresh.
Generate reference changes from upstream XML only. The table check cannot
establish event timing, resource ownership or client-visible behavior.

### Multi-GPU DRM

Blood tests cover local/PRIME/CPU-copy route selection and card identity in
`backend/drm/drm_routes_tests.blood`; `backend/drm/wayland_drm_tests.blood` exercises synthetic
multi-card distinct-object-id matching and pitched row copies without opening
a seat. Physical driver and dock behavior still needs a real seat (see
`docs/BACKLOG.md`).
