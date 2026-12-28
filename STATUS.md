# instantWM in Blood — implementation status

Rewrite of instantWM (Rust, `../instantWM`) in Blood. Package: `instantwm/`
(entry `instantwm.main`). Built with Blood 0.0.25; `BLOOD_CC=clang-19`
(debug native linking currently needs `--release`; VM tests work in debug).
Detailed parity/evidence lives in `docs/architecture/PARITY.md`, `docs/architecture/PROTOCOLS.md`,
`docs/audits/RUST-PARITY-AUDIT-2.md`, `docs/notes/TECH-DEBT.md`, `docs/audits/C-AUDIT.md`,
`docs/audits/QA-FINDINGS*.md` and `docs/BACKLOG.md`; layout and workflow in `AGENTS.md`.

## Done

- **Multi-GPU DRM** — one EGL renderer can drive multiple KMS devices on
  its seat. Secondary outputs use card-prefixed names such as
  `card1-HDMI-A-1`. Connectors on the renderer keep their original names.
  EVDI and UDL use CPU readback into double-buffered dumb buffers. Other
  devices try linear PRIME import first when supported. Secondary commits
  block, so slow docks can affect frame pacing. The eight-head limit remains.
  Only the renderer offers leases. Removing the active EGL renderer requires
  a session restart. [Hardware acceptance](docs/BACKLOG.md#physical-seat-acceptance)
  is pending.

- **Wayland wire checks** — [protocol checker](scripts/check_wayland_protocols.py)
  compares compiled descriptors to XML and pinned extension signatures.
  Blood explores all 16 DMA-BUF plane subsets and the consumed state.
  A private client checks that failed creation still forbids another add.

- **Types / model / layout**: geometry, tag masks, refined tag numbers,
  snap graph, modifiers, colors, size hints, monitor-position parsing; weighted
  split tree with invariants, presets, Auto/Force insertion, constrained spans,
  resize/swap/promote, lenses/slots, per-tag tree memory, gaps, insertion-target
  planner, placement session; monitors own clients with stack/z-order/history,
  placement × presentation modes (real/fake/armed fullscreen, maximized), saved
  floating geometry, scratchpads, invariant diagnostics (`Model.invariant_violations`).
- **Core logic**: arrange pipeline, focus resolution/transactions/modal
  redirect/directional edge policy/`last_client`, tag/view ops with focus
  handoff, floating transitions/fullscreen protocol/scratchpad lifecycle, rules
  engine (including pending temporary rules and explicit security-context
  sandbox matchers), client lifecycle/visibility projection, property-change
  rule/urgency/transient handling, window management with focus tracking.
- **Actions / config / keyboard**: full action catalog with runtime dispatch,
  config get/set/toggle/list runtime API and `ConfigEffect` application;
  validated full TOML schema (themes/colors, fonts, window, bar, layout, tags,
  focus, animations, cursor, systray, keyboard, input, monitors, rules,
  keybinds, desktop keybinds, modes, hooks, tablet buttons, mouse buttons),
  include-aware loading/reload, full `--print-config` template, generated
  xkbcommon keysym table with hints, keyboard layout application on every
  backend, config-driven mouse chords and button bindings.
- **Runtime**: single backend-neutral event loop split into events/input/
  client_messages/tray/menu_runtime/monitors/loop/animation; hover/drag/title-
  drag/tag-drag/tree-resize/slop/overlay modules; focus/hover policies;
  thresholded Super+client drags; hover/drag/drop paths; pointer warp policy
  (`wm/warp.blood`), sidebar volume swipe and bottom-bar swipe/click-hold
  gestures (`wm/gestures.blood`), latched/hysteretic top-right hot corners
  (`wm/hot_corner.blood`, deliberately immune to slow-motion/jitter thrash),
  WM touch drag capture (`wm/touch.blood` + deferred touch claim handshake),
  wallpaper helper lifecycle manager (`services/wallpaper.blood`), animations (spawn,
  tag-slide, layout preview, per-effect durations, border-width interpolation +
  anchored frames); live input-config apply fingerprint (`runtime/input_apply.blood`);
  spawn
  environment (`DESKTOP_STARTUP_ID`, hook env, `INSTANTWM_SOCKET`,
  `INSTANTWM`/`INSTANTWM_BACKEND`, display env, `XDG_ACTIVATION_TOKEN` on
  Wayland/DRM, pending-launch tracking); `INSTANTWM_LOG` leveled logger.
- **Backends**:
  - **X11**: xcb connection with C host for Xft/FreeType drawing, RandR
    mirror/refresh/VRR/lid policy, EWMH/ICCCM properties, `WM_STATE`,
    `WM_TAKE_FOCUS`, `_NET_WM_MOVERESIZE` (CSD grips), offscreen-parking
    visibility transactions, themed libxcb-cursor cache shared by root/bar and
    active grabs, XEmbed systray, X11 session environment export.
  - **Nested Wayland**: libwayland-server compositor with EGL/GLES2
    composition, xdg-shell/layer-shell, XWayland, clipboard/primary/DnD,
    popup grabs, layer exclusive zones, idle/session-lock/screencopy,
    dmabuf+explicit sync, presentation/viewporter/fractions/tearing, activation
    tokens, cursor-shape, pointer constraints/relative/warp/shortcuts-inhibit/
    virtual input, gestures, tablet-v2, touch, text-input-v3/input-method-v2
    with popup compositing, foreign-toplevel, output management/power,
    ext-workspace (runtime tag sync), transient seat, xdg-toplevel-icon display
    in bar title cells, xdg-toplevel-drag with WM drag handshake, renderer
    output fractional scale/rotation/transform + buffer transforms + mirror-fit projection
    (contain/cover), xdg-shell v5, layer-shell v4, synchronized/stacked
    subsurfaces with recursive input hit testing, client cursor surfaces +
    compositing/export, tablet-v2 DRM/libinput translation, configured
    DRM tablet pad actions, live nested/DRM
    input config apply, image-copy-capture (shm/dmabuf/cursor), gamma-control
    (GLES2), DRM-lease protocol paths, security-context filtering and sandbox
    metadata.
  - **DRM/KMS**: libseat/udev/libinput/GBM/EGL/atomic-flip/VT policy and pure
    session state model. Hotplug retains scanouts with matching KMS IDs
    and mode, including pending flips. Plane and connector assignment use
    the Blood matcher. See [physical checks](docs/BACKLOG.md#physical-seat-acceptance).
- **UI**: bar model/paint/hit-test/i3bar status parsing/status sources/clock
  fallback, per-monitor tag slots, xdg-toplevel-icon icons, external
  `instantmenu` integration for choosers/tray, native tray menu pointer
  selection, tray (embedded StatusNotifierWatcher + XEmbed + theme-first icons
  + DBusMenu refresh), GlobalShortcuts portal client and
  `org.freedesktop.impl.portal.desktop.instantwm` backend service with
  persistence/prompt model, X11 portal trigger grabs, menu/draw interception
  and config-reload reserved-chord sync. Highlight clipping, status-click mode
  reset and action edge parity landed.
- **D-Bus / IPC / session**: JSON IPC server/`ctl` split into socket/persist/
  query/command modules; desktop hooks, autostart, reload, monitor lifecycle;
  D-Bus host helpers; systray watcher/SNI.

## Remaining / limits

Use the [current queue](docs/BACKLOG.md) for runtime gaps, hardware
verification and pending UX decisions. Historical audits include closed
items. [Protocol coverage](docs/architecture/PROTOCOLS.md) and [technical debt](docs/notes/TECH-DEBT.md)
give more detail by subsystem.

- `instantwmctl` is provided via the `ctl` IPC client in this package; separate
  helper binaries (`instantwm-*`) are replaced by instantmenu/in-process paths.

## Verification

Built with Blood 0.0.25, clang-19 and `BLOOD_JOBS=1`. The current test
inventory is checked by `python3 scripts/check_test_boundaries.py`
(1,958 tests across VM/native engines, including 149 verification models);
run `just check`, `just test`, and `just test-native` for the current
pass/refusal matrix. Engine refusals are expected and reported separately
from failures; the exhaustive tag-view model belongs to the native suite.

The [visibility model](instantwm/runtime/visibility_model_tests.blood)
exhausted all 128 frame states and 64 pointer configurations on both engines. See [benchmarks](instantwm/bench/README.md)
for the scope of that proof and timing measurements.

The [hover model](instantwm/runtime/hover_model_tests.blood) explores nine
pointer zones and explicit focus changes with either a covered tile or a
separate float. It checks coordinate hit testing, focus effects, cursor and
geometry. [The Xvfb regression](scripts/check_floating_focus.sh) also checks
real keyboard focus after one-pixel motion and on entry into the exposed tile.

The [monitor model](instantwm/runtime/monitor_model_tests.blood) checks six
starting topologies against seven incoming snapshots, including no outputs,
with the first or last monitor selected. It checks the real reconciliation
result before projecting it onto the next topology. The
[RandR test](scripts/check_randr_resize.sh) changes modes twice on Xvfb.

DRM and nested Wayland share compositor dispatch, event translation,
frame completion and the bar painter. The [backend checks](docs/BACKEND-CONFORMANCE.md)
cover 120 event cases and 16 simulated DRM frame conditions.
The headless DRM regression checks exclusive layer keyboard focus and
Super+Enter delivery after the menu disconnects. The Weston check also
launches instantmenu when installed. [Physical seat checks](docs/BACKLOG.md#physical-seat-acceptance)
remain necessary for KMS, libseat and libinput.

`BLOOD_JOBS=1` serializes native tests
because the X11 cases share the `xvfb-run` display. Blood check, the release
build (`instantwm` and `ctl`), `scripts/check_backend_conformance.py` and
`scripts/check_nested_session.sh` (including an XWayland `xterm` tag-switch
pixel check and a real Kitty Wayland EGL launch) passed.
Lint still reports warnings and advice. See [Testing](docs/TESTING.md) for commands
and [iteration notes](docs/notes/ITERATION.md) for benchmarks.
