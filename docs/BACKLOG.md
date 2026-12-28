# Rewrite queue

Start with [status](../STATUS.md) and the relevant module header (see
[AGENTS.md](../AGENTS.md)). The completed verification pass and the earlier
queue are in git history and the [archive](archive/README.md); check the
implementation and nearby tests before reopening an old OPEN or PARTIAL label.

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

See [protocol coverage](architecture/PROTOCOLS.md) for individual interfaces,
[backend conformance](BACKEND-CONFORMANCE.md) for the service matrix, and the
[archive](archive/README.md) for dated audit notes.
