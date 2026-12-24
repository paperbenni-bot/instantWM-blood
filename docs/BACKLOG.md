# Queued work

## Adversarial client robustness wave (queued after the current worktrees land)

Dispatch one or more subagents to write small adversarial X11 and Wayland
clients, run them through instantWM Blood on both backends, and harden the WM
wherever it mishandles them. The point is to find gaps in real-client
handling that the normal happy-path apps never exercise.

- **X11 adversarial apps** (build in a scratch dir, run under X11 in Xvfb and
  nested XWayland): override-redirect popups/tooltips/menus and borderless
  windows, input-only windows, windows with min/max/aspect/size-increment
  hints, transient-for dialogs and modal windows, zero/1x1 size windows,
  clients that ignore ConfigureNotify (ICCCM negotiation), map/unmap/withdraw
  storms, pre-map `_NET_WM_STATE` (fullscreen/maximized/above/below),
  urgency hints, clients without `WM_DELETE_WINDOW`, multiple top levels in
  one process / same WM_CLASS, missing WM_CLASS or WM_NAME, ARGB/shape
  clients, pointer/keyboard grabs and confined pointers, `WM_TAKE_FOCUS`
  clients, clients that resize themselves while tiled.
- **Wayland adversarial clients**: xdg popups with grabs, repositioning and
  constraint violations, nested subsurfaces, layer-shell surfaces with
  exclusive zones/margins/all four anchors/resizes, fractional-scale and
  buffer-scale changes, client-destroyed buffers on commit, fifo/commit
  timing misuse, dmabuf imports with odd formats/modifiers, pointer
  constraints/locks and relative pointer, keyboard-shortcuts inhibit,
  xdg-activation token reuse, clients that commit before configure,
  multiple seats/touch, xdg-toplevel-icon and transient seat misuse.
- **Hardening goal**: the WM must not crash, hang, leak, steal focus, lose
  track of a client, misplace borders or leave a client unresponsive when any
  of these misbehaves. Every fix needs a regression test; genuine UX/design
  questions go to the user rather than being encoded in tests.

## Remaining parity / debt

- DRM/KMS hardware verification (`TODO(hw)`: no GPU on this machine; policy
  is tested).
- Unchecked Wayland protocols in `PROTOCOLS.md` (tablet-v2, input-method-v2
  full flow, wlr-gamma-control, wp_drm_lease, touchpad hints,
  ext_image_copy_capture, security-context, transient seat if not landed).
- TECH-DEBT W6 (structural splits after W4/W5), remaining C-AUDIT waves
  (7+ after wave 6 selection/DnD).
- `blood lint` clusters: 173 `unwired_export` entries and the remaining
  `clone_in_loop` / `empty_catch_swallow` / `silent_catch` batches
  (see `TECH-DEBT.md` Appendix C).
- `STATUS.md`/`PARITY.md` stale entries once the current wave lands.
