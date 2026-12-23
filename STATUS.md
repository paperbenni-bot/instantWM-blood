# instantWM in Blood — implementation status

Rewrite of instantWM (Rust, `../instantWM`) in Blood. Package: `instantwm/`
(entry `instantwm.main`). Built with Blood 0.0.19; `BLOOD_CC=clang-19`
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
- **X11 backend** (`x11.blood`, `x11_host.c`, `x11_backend.blood`): 63-method
  flat `XcbHost` extern service over one xcb connection, Xft drawing in C;
  `X11Backend` layer translating events/effects, property decoding, key and
  button grabs, pointer drags. A real client is adopted and tiled under Xvfb.
- **Bar** (`bar.blood`): snapshot model, tag/window schemes, i3bar block
  parsing, paint list, exact hit-test order.
- **IPC** (`ipc.blood`): request/response types over std.Json, pure query
  dispatcher, socket path rules.

Tests: `blood test --engine vm` (debug), `blood test --release --engine native`
under `xvfb-run` for the host tests, plus property tests in `verify_tests.blood`
(`blood test --release --engine native verify_tests.blood`).

## Not done yet

- Bar painting isn't driven by the runtime yet (bar windows exist, the scene
  builder isn't called from the loop), hover/mouse on the bar.
- IPC server loop (accept/read/respond) and the `instantwmctl` client binary.
- Status command source (i3status-rs autodetect, plain text fallback,
  click events), systray (XEmbed), layout menu / window menu / property UI.
- Overview arrangement, animations, monitor configuration policy,
  wallpaper, hooks, autostart, persist-config.
- Mouse interactions beyond basic drag (resize edges, tag dragging, slop).
- Wayland backend (planned: wlroots host over C FFI; `nested`/`drm` print
  "not implemented yet").

## Known environment notes

- Native (debug) linking fails with a TLS mismatch between generated objects
  and the std archive; `--release` works. Use `BLOOD_CC=clang-19`.
- Wayland nested compositor support depends on wayland/wlroots dev packages.
