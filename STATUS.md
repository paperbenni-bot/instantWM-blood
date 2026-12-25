# instantWM in Blood — implementation status

Rewrite of instantWM (Rust, `../instantWM`) in Blood. Package: `instantwm/`
(entry `instantwm.main`). Built with Blood 0.0.22; `BLOOD_CC=clang-19`
(debug native linking currently needs `--release`; VM tests work in debug).
Detailed parity/evidence lives in `PARITY.md`, `PROTOCOLS.md`,
`docs/RUST-PARITY-AUDIT-2.md`, `TECH-DEBT.md`, `C-AUDIT.md`,
`docs/QA-FINDINGS*.md` and `docs/BACKLOG.md`; module map in `docs/CODEMAP.md`.

## Done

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
  wallpaper helper lifecycle manager (`wallpaper.blood`), animations (spawn,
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
    output scale/rotation/transform + buffer transforms + mirror-fit projection
    (contain/cover), xdg-shell v5, layer-shell v4, synchronized/stacked
    subsurfaces with recursive input hit testing, client cursor surfaces +
    compositing/export, tablet-v2 DRM/libinput translation, live nested/DRM
    input config apply, image-copy-capture (shm/dmabuf/cursor), gamma-control
    (GLES2), DRM-lease protocol paths, security-context filtering and sandbox
    metadata.
  - **DRM/KMS**: libseat/udev/libinput/GBM/EGL/atomic-flip/VT policy and pure
    session state model; hardware paths remain `TODO(hw)` (no GPU/seat on this
    machine).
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

- See `docs/BACKLOG.md`, `PARITY.md`, `PROTOCOLS.md`, and
  `docs/RUST-PARITY-AUDIT-2.md` for the live checklist. Highlights:
  - DRM/KMS hardware verification (`TODO(hw)`) and hardware-dependent protocol
    paths (KMS gamma, DRM lease output handover, DRM modeset/transform/scale).
  - Remaining protocol/parity items: cursor capture snapshot
    scale/orientation policy (UX), fractional output scale host ABI (integer
    scale only), screenshot/capture orientation policy (UX), parent tablet
    scaled-coordinate mapping (DRM/nested host), tablet hardware verification
    (`TODO(hw)`), DRM touch `map_to_output` live config refresh / hardware
    verification (`TODO(hw)`; mapping/transform semantics wired), portal visual
    prompt UX, and residual adversarial OPEN items in
    `docs/ADVERSARIAL-X11.md`/`docs/ADVERSARIAL-WAYLAND.md`.
  - TECH-DEBT W6 residual items and C-AUDIT deferred mirrors/waves.
  - UX/design questions collected in `docs/QA-FINDINGS*.md` awaiting user
    decisions (never encoded into tests before confirmation).
- `instantwmctl` is provided via the `ctl` IPC client in this package; separate
  helper binaries (`instantwm-*`) are replaced by instantmenu/in-process paths.

## Verification

- `BLOOD_CC=clang-19 blood check`
- `BLOOD_CC=clang-19 blood test --engine vm` — **1559 picked, 997 executed,
  997 passed, 0 failed, 562 refused** (Blood 0.0.22, commit `bcf5b2c`).
- `TMPDIR=/home/benjamin/stuff/.tmp xvfb-run -a -s "-screen 0 1280x800x24"
  BLOOD_CC=clang-19 blood test --release --engine native` — **1559 picked,
  1547 executed, 1547 passed, 0 failed, 12 refused** (one earlier rerun
  reported one uncaptured transient failure; two subsequent full runs passed).
- Benchmarks were refreshed against `d717177` (`README.md`/`docs/ITERATION.md`;
  108,133 `.blood` lines then); current tree is larger (new protocol/DRM
  tests and host wiring merged after that snapshot).
- `cd instantwm && BLOOD_CC=clang-19 blood build --release` — ok.
- Counts move as tests are added; refused tests are VM-only tape/fuzz or
  native-only host tests as appropriate.
