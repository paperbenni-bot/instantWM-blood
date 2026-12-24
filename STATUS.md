# instantWM in Blood — implementation status

Rewrite of instantWM (Rust, `../instantWM`) in Blood. Package: `instantwm/`
(entry `instantwm.main`). Built with Blood 0.0.21; `BLOOD_CC=clang-19`
(debug native linking currently needs `--release`; VM tests work in debug).

## Done

- **Types** (`types.blood`): geometry, tag masks, refined `TagNumber`/`Percent`,
  snap graph, modifiers, colors, size hints, monitor position parsing.
- **Layout engine** (`layout.blood`, `layout_manager.blood`): weighted split
  tree with invariants, MasterStack/Grid/BottomStack presets, Auto/Force
  insertion scoring, constrained spans, resize/swap/promote, lenses vs slots
  with per-tag tree memory, master count, gaps.
- **Model** (`model.blood`): monitors own clients (Vec + stack + z-order +
  per-tag state), placement x presentation modes (real/fake/armed fullscreen,
  maximized), saved floating geometry, scratchpad snapshots.
- **Core logic** (`arrange.blood`, `focus.blood`, `tags.blood`,
  `floating.blood`, `rules.blood`, `manage.blood`): arrange pipeline, focus
  resolution + modal redirect + directional edge policies, tag ops, floating
  transitions, fullscreen protocol, scratchpad lifecycle, rules engine,
  client lifecycle and visibility projection.
- **Actions** (`actions.blood`): 110-name catalog and dispatcher,
  `config_runtime.blood` get/set/toggle.
- **Config** (`config.blood`, `config_toml.blood`, `config_decode.blood`):
  typed effective config, 7 themes, TOML decoding, keysym table, default
  keybind chords, merge semantics.
- **Keyboard** (`keyboard.blood`): binding scopes, sticky-lock cleanup,
  placement chord rules, transient modes.
- **Backend boundary** (`backend.blood`): Blood effect service `Backend`
  with a `FakeBackend` layer for tests.
- **Runtime** (`runtime.blood`): event loop, effect application, EWMH
  messages, output reconciliation.
- **X11 backend** (`x11.blood`, `x11_host.h`, `x11_backend.blood`): 75-method
  flat `XcbHost` extern service over one xcb connection, Xft drawing in C;
  `X11Backend` layer translating events/effects, property decoding, key and
  button grabs, pointer drags. A real client is adopted and tiled under Xvfb.
- **Bar** (`bar.blood`): snapshot model, tag/window schemes, i3bar block
  parsing, paint list, exact hit-test order.
- **D-Bus** (`dbus.blood`, `dbus_host.c`, `sni.blood`, `portal.blood`):
  StatusNotifierItem tray model/watcher/icons/menus and the GlobalShortcuts
  portal state machine (Unix-fd passing and themed icon lookup are TODO).
- **DRM/KMS session** (`wayland_drm.blood`): libseat, udev discovery,
  libinput, GBM/EGL, atomic flips and VT switching. Hardware paths are
  `TODO(hw)`: this machine has no GPU, so only the policy is unit-tested.
- **IPC** (`ipc.blood`): request/response types over std.Json, pure query
  dispatcher, socket path rules; `ipc_server.blood` binds/accepts/routes.
- **Bar runtime** (`bar_runtime.blood`), **status source** (`status_source.blood`,
  i3bar protocol, i3status-rs autodetect, clock fallback).
- **Overview** (`overview.blood`), **menus** (`menus.blood`), **desktop
  integration** (`desktop.blood`: hooks, autostart, persist-config, reload),
  **ctl client** (`ctl.blood`).
- **Wayland backend** (`wayland_*.c`, `wayland.blood`,
  `wayland_backend.blood`): nested compositor over libwayland-server with a
  parent-side host window, EGL/GLES2 composition, xdg-shell + layer-shell,
  shm buffers, seat input via xkbcommon, headless mode for tests.

Tests: `blood test --engine vm` (debug), `blood test --release --engine native`
under `xvfb-run` for the host tests, plus property tests in `verify_tests.blood`
(`blood test --release --engine native verify_tests.blood`).

## Not done yet

- Wallpaper spawn (no config field yet) and `INSTANTWM_SOCKET` export (Host
  Env has no setter; needs a `setenv` FFI symbol).
- `instantwmctl` needs a second binary entry (single `entry` per package).
- Systray (XEmbed), layout/window menu and property editor UI presentation,
  animations, monitor configuration policy, mouse workflows beyond drags
  (resize edges, tag dragging, slop drawing).
- Wayland: clipboard transfer, popup constraint math, layer exclusive
  zones, screenshots, XWayland absent; the DRM session needs hardware
  verification.
- Systray: StatusNotifier integration into the bar (model exists), themed
  icon lookup, D-Bus menu presentation; XEmbed tray wired only in part.
- Bar text measurement uses a 7px/byte fallback until backend metrics flow.
- `focus in overview`/hover polish and per-feature tests keep growing.

Tests: 666 pass on the VM engine; 889 pass natively under Xvfb (the 12
VM-only fuzz/tape tests are refused natively). Counts move as tests are added.

## Known issues found while capturing screenshots

- `Super+Shift+2` (set client tag) had no visible effect: the window stayed on tag 1.
- `Super+Shift+space` (toggle floating) once unmapped every client; switching tags re-mapped them.
- Newly mapped clients can take 2-5 s before they are redrawn into the layout.
- Overview renders xterm windows as ~1px dots (card size derived from a bad client size) while other clients get real thumbnails.

## Known issues (nested backend, found 2026-12-23)

- IPC status hardcodes `backend: "x11"` even in a nested session.
- Bar windows ignore Map/Unmap: a hidden or fullscreen bar is still composited.
- Bar geometry is fixed at creation; host-window resizes leave it stale.
- Concurrent `blood` builds in one store can transiently fail on a missing
  `dbus-arch-deps.h` include; a retry succeeds.

## Known environment notes

- Use `BLOOD_CC=clang-19`. The 0.0.19 dev std archive has a TLS mismatch that
  GNU ld.bfd rejects (upstream issue #59, fixed after 0.0.19). With `lld`
  installed (or `--release`, or the VM engine) debug native builds link fine.
- Wayland nested compositor support depends on wayland/wlroots dev packages.
