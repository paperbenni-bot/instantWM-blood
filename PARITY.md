# Rust to Blood parity

Use [implementation status](STATUS.md) for feature coverage and the
[remaining work](docs/BACKLOG.md) for verification gaps. The
[original audit](docs/PARITY-HISTORY.md) and
[function audit](docs/RUST-PARITY-AUDIT-2.md) compare specific revisions
against Rust `dc307359`. Their open labels are historical.

## Tracing the original high-severity findings

All paths below are relative to `instantwm/`. Each row points to the
implementation to inspect when checking a regression.

| Finding | Current implementation |
| --- | --- |
| H1–H3 focus and hover | `wm/focus.blood`, `runtime/events.blood`, `runtime/mouse_runtime.blood` |
| H4–H6 snap, drop and mouse bindings | `wm/drags.blood`, `wm/title_drag.blood`, `runtime/input.blood`, `config/config_decode.blood` |
| H7–H8 X11 messages and visibility | `backend/x11_backend.blood`, `runtime/client_messages.blood`, `wm/manage.blood` |
| H9 overview restore | `core/core_state.blood`, `wm/overview.blood` |
| H10–H11 reload and configuration | `config_load.blood`, `config/`, `runtime/loop.blood` |
| H12 monitor policy | `backend/monitor_policy.blood`, `runtime/monitors.blood`, `wayland_drm.blood`, `wayland_drm.c` |
| H13 keyboard layout | `core/keyboard.blood` and the three backend implementations of `set_keyboard_layout` |
| H14 Wayland input | [Protocol coverage](PROTOCOLS.md), `wayland_input*.c`, `wayland_drm.c` |
| H15 tray | `backend/systray.blood`, `runtime/tray.blood`, `sni.blood`, `x11_tray.c` |

## Behavior worth preserving

- Hot corners latch on entry, remain quiet on startup and require leaving
  the larger zone before they can fire again.
- The compositor draws the selection for `draw_window` and applies its bounds
  to the pinned client. The action finishes on release without opening a
  second selector.
- Monitor layout uses logical units on DRM and framebuffer units on X11.
  A DRM mirror presents its source and adds no second workspace.
- The standalone client lives in `ctl/`. Use the
  [manual](instantwm/instantwm.1) for bindings and IPC examples.

For test commands see [the contributor guide](AGENTS.md). Passing the
headless suite does not establish hardware parity.
