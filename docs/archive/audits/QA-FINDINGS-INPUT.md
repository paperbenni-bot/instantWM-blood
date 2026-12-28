# Live input configuration apply (M12 residual, branch `wt/inputapply`)

Base `4eb4e1c`, Blood 0.0.22. Scope: backend application of `[input.*]`
configuration, live wiring for IPC `Input` / `Config Set input.*` / reload,
startup apply and tests. No C host files were changed.

## Rust parity findings (original read-only)

- **DRM:** `src/backend/wayland/input/drm.rs` `configure_device` applies
  tap, natural scroll, accel profile, pointer accel (clamped) and left-handed
  to each libinput device; `reconfigure_all_devices` re-applies every tracked
  device when `PendingWork.input_config` is consumed in
  `runtime/drm/session.rs`. `scroll_factor` is compositor-level, not libinput.
  No matching `[input.<type>]`/`[input."*"]` entry falls back to
  `InputConfig::default()` (`tap = Enabled`).
- **Nested Wayland:** `runtime/winit.rs` clears `PendingWork.input_config`
  without libinput work; `input/pointer/axis.rs resolve_scroll_factor` reads
  the current config on every axis frame. Blood's host applies the equivalent
  at forwarding time through `wmwl_set_scroll_factor`.
- **X11:** Rust queues `PendingWork.input_config` on config edits/reload but
  the X11 runtime never consumes it and has no XInput/libinput apply.
  Therefore X11 stays config-only in Blood too; no unsupported XInput
  behavior was invented.

## Implementation

- `Backend.apply_input_config(patches)` default no-op
  (`runtime/backend.blood`).
- Nested Wayland (`backend/wayland/wayland_backend.blood`):
  `wayland_scroll_factor_x10000` resolves `type:pointer` -> `type:touchpad`
  -> `*` with `scroll_factor_of`, clamps to the host 1000x bound and encodes
  1/10000 fixed-point; `wayland_apply_input_config` calls
  `WlHost.set_scroll_factor`; `WaylandBackend` overrides
  `apply_input_config`.
- DRM (`backend/drm/wayland_drm.blood`): `WaylandDrmBackend.apply_input_config` calls
  `drm_apply_input_config`, which queries the live host device list
  (`WlHost.drm_input_devices`) on every call and pushes each device's resolved
  libinput settings through `WlHost.drm_input_config`. Pure
  `drm_plan_input_configs` / `DrmInputCall` cover the host arguments (device
  index, type-key/wildcard resolution, clamped accel thousandths, unset
  sentinels) including a device list that grew between applies. Fixed the
  selector fallback `drm_resolve_device_patch` from an all-unset patch to
  `InputCfgPatch.new()` so an empty config enables tap like Rust
  `InputConfig::default()`.
- Runtime wiring (`runtime/input_apply.blood`, `runtime/runtime.blood`,
  `runtime/loop.blood`, `session.blood`):
  `input_config_fingerprint` is a sorted-key stable fingerprint of every
  `InputCfgPatch` field; `tick_input_config` compares it with
  `Runtime.input_config_fp` and calls `Backend.apply_input_config` only on
  change. The loop calls it after config/reload ticks. `run_session` applies
  the config once at startup through `session_apply_input_config`; the
  `Runtime` constructor seeds `input_config_fp` from the same config so the
  first tick does not duplicate the apply. Removed the old backend-specific
  nested scroll-factor call and DRM startup call from `session.blood`.
- `ConfigEffect.Input` semantics are unchanged: runtime config edits validate
  and store the map and emit no immediate `Effect`; the fingerprint tick applies
  it. `PersistConfig Set input.*` applies live through the same state update;
  `PersistInput` remains TOML-patch-only until reload (pre-existing behavior).

## Tests

- Pure VM: `input config fingerprint is empty and stable across key order`,
  `input config fingerprint tracks every input field`, `wayland scroll factor
  host encoding resolves and clamps`; DRM resolver-updated test and
  `drm input call plan resolves each live device and host arguments` (device
  order/addition, wildcard/type/default tap fallback, clamping, unset
  sentinels).
- Native runtime: `ipc input commands and config set reach backend once per
  change` (real socketpair IPC `Input.Tap`, all IPC Input commands, `Config
  Set`, `Config SetMany`, no-op repeats, unrelated config keys), `config reload
  reapplies changed input config and skips unchanged`, `session startup input
  apply is applied once and first tick is a no-op`, `nested wayland backend
  applies input config to host scroll factor`, `drm backend apply input
  config reaches the host seam without a session`.

## Failing-before evidence

Temporary behavior disable (sources restored): removed the
`Backend.apply_input_config` calls from `tick_input_config` and
`session_apply_input_config`, so IPC/Config Set/reload only mutated config as
on the base tree. Filtered native release run (`-k input -k "reload reapplies"`):
picked=30 executed=30 passed=27 **failed=3** refused=0:
- `ipc input commands and config set reach backend once per change` failed at
  `p1.calls == 1` (`0 != 1`);
- `config reload reapplies changed input config and skips unchanged` failed at
  `p1.calls == 1`;
- `session startup input apply is applied once and first tick is a no-op`
  failed at `p0.calls == 1`.

Log: `/home/benjamin/stuff/.tmp/inputapply-failing-before.log`. The base tree
also lacks `Backend.apply_input_config`, so the new backend-seam tests could not
compile against base.

## Verification (clean shared-store checkout marker, no workspace warning)

- `BLOOD_CC=clang-19 blood check --db .../.blood`: ok.
- Full VM: picked=1498 executed=979 passed=979 refused=519 failed=0 (exit 2,
  refusals expected).
- Full native release under Xvfb: picked=1498 executed=1486 passed=1486
  refused=12 failed=0 (exit 2, refusals expected).
- Release build: ok (`instantwm.main -> instantwm`).

## UX sanity gate / residuals

1. **X11 stays config-only (Rust parity).** `instantwmctl input ...` and
   `Config Set input.*` on X11 update TOML/live config and report success, but
   do not change X server pointer/touchpad behavior (X11 has no XInput/XI2
   apply in Rust). UX question: should a future wave add optional XI2 pointer
   acceleration/tap mapping for X11, or keep explicit Rust parity?
2. **DRM default tap parity change.** Empty `[input.*]` now resolves the config
   default (`tap = enabled`), matching Rust `InputConfig::default()`; previously
   Blood sent all-unset libinput values when no selector matched. This is a
   behavior correction, flagged for hardware QA.
3. **DRM hardware verification TODO(hw).** `wmwl_drm_input_config` on real
   libinput devices, hotplug device list timing and per-device settings are
   exercised at the pure host-argument plan level plus a no-session native seam
   smoke, not on physical hardware. Existing C hotplug handling applies the
   last stored cfg until the next Blood reapply; the next config change or
   tick-driven apply refreshes it from the live device list.
4. **Nested host scroll factor has no getter.** Native tests verify the backend
   seam plus `wmwl_set_scroll_factor` valid/invalid handle returns and pure
   fixed-point encoding; host-internal factor readback is not observable
   without adding C test hooks. Existing C axis tests cover factor scaling.
5. **`map_to_output`** is stored/fingerprinted and DRM touch mapping/transform
   resolution is wired (selector precedence, LIBINPUT_OUTPUT_NAME fallback,
   automatic sole-output/layout behavior, output rect/transform/scale mapping,
   live config/output refresh). Real DRM/libinput hardware verification remains
   TODO(hw) on this machine; native coverage is host-injected/pure-policy.
6. **`PersistInput`** writes TOML only and does not mutate live state until
   reload, unlike `PersistConfig Set input.*` (live) and Rust's persisted input
   edit path; left unchanged to keep the existing persist module untouched.
7. **Apply timing:** live edits reach the backend on the next runtime loop tick
   (same tick after IPC/reload), not synchronously inside the IPC response.
   Repeated/no-op config values do not call the backend thanks to the
   fingerprint.
