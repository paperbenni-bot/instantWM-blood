# Rewrite queue

Start with [status](../STATUS.md) and the relevant section of the
[code map](CODEMAP.md). The [previous queue](BACKLOG-HISTORY.md),
[parity audit](../PARITY.md) and adversarial reports record multiple
revisions. Check the implementation and nearby tests before acting on an
old OPEN or PARTIAL label.

## Runtime gaps

- Verify DRM tablet pad actions on hardware. Check device-specific
  and generic bindings, release handling and unmatched client delivery.
- Check live DRM touch remapping after reload with an already attached
  device. `drm_apply_input_config` already sends a fresh rule snapshot.
  Exercise replacing and removing a mapping without reconnecting.
- Verify nested parent scale changes on a running compositor. The headless
  projection tests cover fractional output configuration and rotation.

## Hardware and UX

- Exercise KMS modesets, transforms, scaling, gamma and lease handover on a
  dedicated seat. Verify touch and tablet delivery on physical devices.
- Resolve cursor snapshot scale, capture orientation and portal prompt
  behavior with the user before changing those defaults.
- Preserve the confirmed hot-corner behavior. Startup inside a corner is
  silent and reactivation requires leaving the larger hysteresis zone.

See [protocol coverage](../PROTOCOLS.md) for individual interfaces and
[technical debt](../TECH-DEBT.md) for structural work.
