# instantWM in Blood

A rewrite of [instantWM](../instantWM) (a hybrid tiling/floating window manager
for X11 and Wayland) in [Blood](https://blood-lang.org/), a memory-safe systems
language with typed effects.

## Layout

```
instantWM-blood/
├── STATUS.md              # what is implemented, what remains
├── instantwm/             # the WM package
│   ├── package.blood      # manifest (deps: toml; test: verify; C: x11/wayland hosts)
│   ├── main.blood         # CLI entry, backend selection
│   ├── types.blood        # geometry, tags, snap graph, modifiers, colors, hints
│   ├── model.blood        # monitors own clients; placement x presentation modes
│   ├── layout.blood       # weighted split tree, presets, auto/force insertion
│   ├── layout_manager.blood
│   ├── arrange.blood      # borders, gaps, snap, fullscreen, z-order projection
│   ├── focus.blood        # focus resolution, modal redirect, directional focus
│   ├── tags.blood         # tag views, client tagging, sticky, distribute
│   ├── floating.blood     # floating/snap/fullscreen/scratchpad transitions
│   ├── rules.blood        # window rules
│   ├── manage.blood       # client lifecycle, visibility projection
│   ├── actions.blood      # 110 named actions, catalog and dispatcher
│   ├── config*.blood      # typed config, themes, TOML decode, runtime keys
│   ├── keyboard*.blood    # binding scopes, layout state
│   ├── backend.blood      # Backend effect service (swappable in tests)
│   ├── runtime.blood      # event loop
│   ├── x11*.blood, x11_host.c        # X11 backend (xcb + Xft)
│   ├── wayland*.blood, wayland_host.c # Wayland nested host (libwayland-server + EGL)
│   ├── bar*.blood         # bar scene, paint list, hit test, status
│   ├── ipc*.blood         # JSON IPC protocol and server
│   ├── overview.blood, menus.blood, desktop.blood, ctl.blood
│   └── *_tests.blood
```

## Building

Requires Blood 0.0.19+ and Clang 16+ (19 recommended):

```sh
blood check
blood test --engine vm            # fast, no display needed
blood run --release               # start on X11 (uses $DISPLAY)
blood run --release --backend nested  # inside another Wayland compositor
```

Native tests (X11/Wayland hosts) run under Xvfb:

```sh
xvfb-run -a -s "-screen 0 1280x800x24" blood test --release --engine native
```

## What Blood buys over the Rust original

- **Effects instead of trait-object contexts**: the backend is a `Backend`
  service, so tests `provide { FakeBackend }` and the core never touches X11.
- **Refinement types** (`TagNumber`, `Percent`) make invalid tags and
  percentages unrepresentable at API boundaries.
- **In-place `mut` mutation** replaces the Rust split-borrow gymnastics
  (`WmCtx`/`ClientView` dance).
- **JSON on the wire** (`@derive(std.Json)`) instead of bincode plus a JSON
  fallback.
- **Property tests** (`pkg/verify`) over layout invariants and a pure state
  machine; they already shrank a real generator bug to a minimal case.

See `STATUS.md` for the current feature matrix.
