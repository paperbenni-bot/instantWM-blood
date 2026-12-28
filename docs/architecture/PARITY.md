# Rust to Blood parity

Use [implementation status](../../STATUS.md) for feature coverage and the
[remaining work](../BACKLOG.md) for verification gaps. The
[original audit](../archive/history/PARITY-HISTORY.md) and
[function audit](../archive/audits/RUST-PARITY-AUDIT-2.md) compare specific revisions
against Rust `dc307359`. Their open labels are historical.

## Tracing the original high-severity findings

All paths below are relative to `instantwm/`. Each row points to the
implementation to inspect when checking a regression.

| Finding | Current implementation |
| --- | --- |
| H1–H3 focus and hover | `wm/focus.blood`, `runtime/events.blood`, `wm/hover.blood`, `wm/drags.blood`, `wm/model_helpers.blood` |
| H4–H6 snap, drop and mouse bindings | `wm/drags.blood`, `wm/title_drag.blood`, `runtime/input.blood`, `config/config_decode.blood` |
| H7–H8 X11 messages and visibility | `backend/x11/x11_backend.blood`, `runtime/client_messages.blood`, `wm/manage.blood` |
| H9 overview restore | `core/core_state.blood`, `wm/overview.blood` |
| H10–H11 reload and configuration | `config_load.blood`, `config/`, `runtime/loop.blood` |
| H12 monitor policy | `backend/common/monitor_policy.blood`, `runtime/monitors.blood`, `backend/drm/wayland_drm.blood`, `backend/drm/drm_host_impl.blood` |
| H13 keyboard layout | `core/keyboard.blood` and the three backend implementations of `set_keyboard_layout` |
| H14 Wayland input | [Protocol coverage](PROTOCOLS.md), `backend/wayland/input/input_host.blood`, `backend/wayland/input/input_ext_host.blood`, `backend/wayland/touch/touch_host.blood`, `backend/drm/drm_host_impl.blood` |
| H15 tray | `backend/x11/systray.blood`, `runtime/tray.blood`, `services/sni.blood`, `backend/x11/x11_tray_host.blood` |

## Behavior worth preserving

- Hot corners latch on entry, remain quiet on startup and require leaving
  the larger zone before they can fire again.
- `draw_window` spawns the backend's external region-selection tool
  (`instantslop` on X11, `slurp` on Wayland/DRM) asynchronously and applies its
  rectangle to the window pinned at trigger time. The tool owns the overlay
  rendering and pointer capture; bar-widget presses start it from the shared
  tick after release so the tool cannot mistake the trigger release for a
  cancellation.
- Monitor layout uses logical units on DRM and framebuffer units on X11.
  A DRM mirror presents its source and adds no second workspace.
- The standalone client lives in `ctl/`. Use the
  [manual](../../instantwm/instantwm.1) for bindings and IPC examples.

For test commands see [Testing](../TESTING.md). Passing the
headless suite does not establish hardware parity.
