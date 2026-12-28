# Rewrite queue

Start with [status](../STATUS.md) and the relevant module header (see
[AGENTS.md](../AGENTS.md)). The [previous queue](history/BACKLOG-HISTORY.md),
[parity audit](architecture/PARITY.md) and adversarial reports record multiple
revisions. Check the implementation and nearby tests before acting on an
old OPEN or PARTIAL label.

## Current verification pass

- [x] Add per-card discovery, hotplug and PRIME or CPU transfer to secondary
  KMS outputs. Exercise reused object IDs, failed commits and frame ownership
  by the route/card/copy tests in `backend/drm/drm_routes_tests.blood` and
  `backend/drm/wayland_drm_tests.blood`.

- [x] Defer client flushing until after Wayland dispatch. The nested gate
  checks a peer that stops reading with surface commits still queued.

- [x] Check bundled Wayland request and event tables and static global
  versions in the nested session gate. Exhaust DMA-BUF params transitions
  and check reuse after failed creation through a real client.

- [x] Check the shared Wayland bar painter and event pump against the
  nested session and the headless DRM layer-shell keyboard test.
- [x] Check consumed arrow repeat, client-owned keys, VT selection and
  device-specific tap rules across hotplug.
- [x] Exhaust output migration and scratchpad lifecycle models, including
  pending hides and reused window IDs. Exercise RandR on a running X server.
- [x] Compare the single-pass resize handles with independent side searches
  and measure the 64-window benchmark.
- [x] Check common event payloads, active session providers and frame
  completion through both Wayland flush paths. See [coverage](BACKEND-CONFORMANCE.md).
- [x] Follow live parent scale and output membership in a single nested
  session. The [Sway check](../scripts/check_nested_scale.sh) covers moves,
  scale changes, output disable/enable and spanning two outputs.
- [x] Reuse compatible KMS scanouts across reprobe and retire flip cookies
  on seat loss. Check the [session and ownership cases](BACKEND-CONFORMANCE.md#behavioral-coverage).
- [x] Exercise held modifiers on VT loss, modifier-first shortcut release,
  tablet pad queue filtering and live touch rule replacement and removal
  through the runtime tick on an attached synthetic device.
- [x] Preserve silent hot-corner startup and hysteresis on reentry. See
  [gesture tests](../instantwm/runtime/input_gesture_tests.blood).
- [x] Deny shortcut requests that need approval when instantMENU is
  unavailable or fails to respond. Send a best-effort desktop notification
  with `notify-send` and preserve existing grants.
- [x] Compare drag targets with the reference planner, including every
  source in a six-leaf master stack. See the [timings](../instantwm/bench/README.md#drag-insertion-targets).
- [x] Check graphics startup order, render-device consistency, Mesa PRIME
  requests and nested Kitty EGL initialization.

## Physical seat acceptance

- Test EVDI and a secondary GPU with the renderer's own panel active and
  disabled. Connect and disconnect during animation, across VT switches and
  after a mode change. Check colors, orientation, client migration, and that
  other outputs keep updating after a failed transfer.

- On a hybrid laptop with an outputless first GPU, start DRM, launch
  `kitty --single-instance` and Ghostty and verify both present frames.
  Check lease discovery uses the selected KMS card.
- Check explicit sync and presentation timing with a real render node,
  including multi-output flips. The synthetic host exercises the logical
  submission boundary and cannot validate scanout timestamps.
- Open the start and shutdown menus from the bar. Dismiss each without
  selecting an action, then open a terminal with Super+Enter. Check text
  and icons with an enlarged bar.
- Hold the swap shortcut in both directions. Release the modifier before
  the arrow, then type in a client. Check that repetition stops immediately.
- Tap, tap again and drag on the touchpad. Repeat after returning from
  another VT and check that disabling tap in the config still wins.
- Switch to another VT with Ctrl+Alt+F3 and return to the compositor VT.
  Check for stuck modifiers, then reconnect a monitor while switched away.
  Confirm the layout and floating windows recover on return.
- With two active heads, hotplug one during flips and after changing its
  mode. Check the other stays lit. Check scaling, transforms, gamma, and
  lease withdrawal and re-offer. Reprobe still revokes leases before
  discovery so the kernel exposes the leased resources.
- Test tablet pad device-specific and generic bindings, releases and
  unmatched client delivery on hardware. Remap an attached touchscreen
  during a gesture, then remove the mapping without reconnecting.

See [protocol coverage](architecture/PROTOCOLS.md) for individual interfaces and
[technical debt](notes/TECH-DEBT.md) for structural work.
