This is a Blood workspace (`workspace.blood` lists member packages).
Run `blood guide` for syntax/laws, `blood guide std` for typed stdlib signatures, and `blood guide list` for all topics.
Run `blood check` and `blood test` after edits (both auto-sync disk).
Run `just check` (or `python3 scripts/check_static.py` plus `blood check`) after edits; `scripts/test.sh vm|native` runs isolated test selections.
Build both binaries with `just build` (works from any subdirectory; `blood build` itself needs a package directory such as `instantwm/`).
Worktree/cache setup is in `scripts/README.md`; raw test setup is in `docs/TESTING.md`.

## Navigation

- `instantwm/` is the WM package (entry `main.blood`): `core/` model/state, `layout/`,
  `wm/` pure logic, `config/`, `runtime/` loop + effect dispatch, `ui/`, `ipc/`,
  `services/` (D-Bus/portal/tray/wallpaper), `backend/{common,x11,wayland,drm}/`,
  `protocols/` vendored Wayland bindings, `generated/`.
- `testclients/` native C test clients; `ctl/` instantwmctl; `scripts/` checks/generators/harnesses;
  `docs/` docs (`docs/README.md` index, `docs/TESTING.md`).
- Production `.blood` files carry a module header comment; tests sit beside code as `<name>_tests.blood`.
  Start from the folder or grep, then read the header. Do not maintain a file-by-file index.

## Invariants

- Pure `core`/`layout`/`wm` code mutates `CoreState`/`Model` and returns `Vec<Effect>`; it never
  calls X11/Wayland. `runtime/runtime.blood` (`apply_effects_rt`) dispatches effects to the `Backend`
  service (`runtime/backend.blood`), implemented by `backend/x11/x11_backend.blood`,
  `backend/wayland/core/wayland_backend.blood`, and `backend/drm/wayland_drm.blood`.
  Tests substitute `FakeBackendLive` / `TextMetrics.Approx`.
- Host C ABI contracts: `instantwm/x11_host.h`, `instantwm/wayland_host.h`. Keep Blood
  `@c_symbol`/FFI declarations, `@repr(C)` layouts, and header prototypes in sync. Host effects
  need the native engine.
- Keep external formats stable: IPC JSON fields/commands, TOML keys, CLI flags/actions, X11 atoms,
  Wayland interfaces. Close linear handles (`Runtime`, `IpcServer`, `StatusSource`, D-Bus, `Fd`) on
  every path.
