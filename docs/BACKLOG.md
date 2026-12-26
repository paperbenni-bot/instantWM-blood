# Rewrite queue

Start with [status](../STATUS.md) and the relevant section of the
[code map](CODEMAP.md). The [previous queue](BACKLOG-HISTORY.md),
[parity audit](../PARITY.md) and adversarial reports record multiple
revisions. Check the implementation and nearby tests before acting on an
old OPEN or PARTIAL label.

## Current verification pass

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

## Physical seat acceptance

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

## Runtime gaps

- Verify DRM tablet pad actions on hardware. Check device-specific
  and generic bindings, release handling and unmatched client delivery.
- Check live DRM touch remapping after reload with an already attached
  device. `drm_apply_input_config` already sends a fresh rule snapshot.
  Exercise replacing and removing a mapping without reconnecting.
- Preserve unaffected scanouts during real KMS topology changes. The
  session coalesces notifications, but `wmwl_drm_reprobe` still tears down
  all outputs before discovery. Check flip and lease ownership on hardware
  before reusing scanouts.

## Hardware and UX

- Exercise KMS modesets, transforms, scaling, gamma and lease handover on a
  dedicated seat. Verify touch and tablet delivery on physical devices.
- Confirm portal prompt behavior with the user: the production default is the
  visual instantMENU approval/conflict editor when a display and presenter are
  available, with headless auto-grant only when no presenter can be shown.
  Cursor snapshot scale and upright capture orientation were confirmed by the
  user and are implemented.
- Preserve the confirmed hot-corner behavior. Startup inside a corner is
  silent and reactivation requires leaving the larger hysteresis zone.

See [protocol coverage](../PROTOCOLS.md) for individual interfaces and
[technical debt](../TECH-DEBT.md) for structural work.
