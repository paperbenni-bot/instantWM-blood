# Moving instantWM to Blood

The long-term goal is zero handwritten production C. Blood should own policy,
protocol state, resource lifetimes, dispatch and backend execution. External
libraries remain dependencies. Track generated code, native test clients and
unsafe Blood separately so moving pointer operations across the ABI cannot
masquerade as a verification gain.

The starting inventory counts physical lines in tracked files, including
comments and embedded tests. There are 34,649 lines in 38 host C files,
3,033 in other headers, 52,181 in generated protocol files and 21,828 in
tests, clients and scripts. See the [earlier audit](docs/C-AUDIT-HISTORY.md)
for historical context.

## Handoff at 4a8b1e1

All five phases remain in progress. The latest inventory counts 35,851 lines
in 36 host implementations, 3,347 host header lines, 52,181 generated protocol
lines and 40,312 lines in tests, clients and scripts. There are 149 verification
models and zero explicit `std.Unsafe` references. Start with
`git status --short` and `python3 scripts/audit_native.py`. Use the
[code map](docs/CODEMAP.md) to find the Blood and C sides of each feature. Keep
migrations in small tested commits and include regression tests for any
behavior changes.

Native protocol regression clients have been moved out of most production C
into dedicated `*_tests.c` sources registered in `package.blood`. Remaining
in-file hooks are mostly internal KMS/libinput/DRM state hooks in
`wayland_drm.c`; keep moving client bodies out as those hosts are ported.

### Completed in this handoff

- DMA-BUF and explicit-sync protocol policy moved to
  `backend/dmabuf_policy.blood` (4 models); clients in
  `wayland_dmabuf_tests.c`.
- D-Bus host request queue/gate/parse/copy and portal pending policy moved to
  `backend/dbus_policy.blood` (4 models) and `dbus_runtime.blood`.
- Tablet-v2 object lifecycle, proximity/focus, cursor gating and pad/axis
  state moved to `backend/tablet_state.blood` (4 models); clients in
  `wayland_tablet_tests.c`. Fixed duplicate tool/pad creation, focus loss,
  stale tool rebind, pad source/dedup and cursor role errors.
- Wayland renderer policy moved to `backend/render_policy.blood`
  (3 models): output projection, mirror fit, surface sizing/UV crop, shm
  sampling, frame pacing and capture layout.
- Wayland core event ring, activation token ring/consume, output bind/scale,
  flush gate and scene band policy moved to `backend/wayland_core_policy.blood`
  (6 models); native clients in `wayland_core_tests.c`.
- Output/bar/compat policy moved to `backend/bar_policy.blood`,
  `backend/ext_compat.blood` and extended `output_config.blood`/`activation.blood`
  (10 models); no-op output apply gating, invalid power mode error and cursor
  default fallbacks fixed; clients in `wayland_misc_tests.c`.
- DRM touch config/mapping, host runtime session/held keys/pad, output/commit
  discovery and connector policy moved to `backend/drm_host_policy.blood`
  (3 models); pure oracles moved to `wayland_drm_tests.c`.
- Extension host policy (bind versions, sandbox filter, workspace names/text,
  toplevel-icon sizes/buffer selection, image-capture target/cursor/dmabuf,
  security-context host lifecycle, gamma ramp state, DRM lease device/uid/
  test-offer policy) moved to `backend/extension_host_policy.blood` and
  extended policy modules (9 models); clients in
  `wayland_extension_host_tests.c`.
- Wayland input host policy moved to `backend/input_host_policy.blood`
  (10 models): seat/dispatch, claimed border buttons, layer keyboard, cursor
  plan, axis delivery, pointer constraints, warp/inhibit/virtual input, key
  routing and shortcut repeat. Keyboard layout client moved to
  `wayland_input_host_tests.c`.
- X11 host policy moved to `backend/x11_host_policy.blood` (8 models): property
  filter, configure/visibility clamp, mask suppression, cursor table, draw/
  font policy, RandR record/lid cache and XEmbed tray bridge; clients in
  `x11_host_tests.c`.
- Host window parent policy moved to `backend/hostwin_policy.blood` (9 models):
  parent output scale, configure/close, protocol lookup, seat caps, key/
  pointer/cursor routing; clients in `wayland_hostwin_tests.c`.
- Desktop host policy moved to `backend/desktop_host_policy.blood` (6 models):
  layer/lock ack, idle timers, screencopy request, foreign-toplevel handles and
  transient-seat cookies; clients in `wayland_desktop_host_tests.c`.
- Removed `host_text_util.c`; all modules now route policy through shared Blood
  transitions and finite models.

### Suggested next change

The policy extraction wave is complete enough that the remaining handwritten C
is predominantly protocol glue, live resource/list/fd/GL/KMS state and FFI
wrappers. To finish the "no handwritten C" goal, start phase 5 by porting host
translation units to Blood using direct libwayland/libc FFI (`extern service`,
`@c_symbol` for interface descriptor globals and function pointer tables,
`std.ffi.Ptr`/`MutPtr` with documented `std.Unsafe` scopes) and removing each
ported source from `package.blood`. Start with self-contained protocol hosts
(`wayland_transient_seat.c`, `wayland_gamma.c`, `wayland_gestures.c`,
`wayland_extra.c`, `wayland_toplevel_ext.c`, `wayland_output_ext.c`,
`wayland_drm_lease.c`), keeping native C regression clients in `*_tests.c` and
preserving C ABI symbols where remaining C modules or tests call them. Then
port the larger hosts (`wayland_core.c`, `wayland_surface.c`,
`wayland_hostwin.c`, and backend drivers), generating request/dispatch tables
from XML where handwritten tables remain. Record every remaining `std.Unsafe`
block and its pointer/lifetime assumptions as it is introduced.

### Last validation and environment

Blood 0.0.24 with clang-19 passed the full serial workspace run at commit
`4a8b1e1`: `blood check` ok and `blood test` reported `picked=1891 executed=1889
passed=1891 failed=0 skipped=0 refused=0 cached=2`. `scripts/check_test_boundaries.py`
reports 1,891 tests and 149 verification models. Focused Xvfb native X11 host
tests also passed 14/14 under `xvfb-run`. Re-run the full workspace suite after
each port wave.

Prefer the [sandboxed runners](docs/TESTING.md). On this machine Bubblewrap
0.9.0 failed with `loopback: Failed RTM_NEWADDR: Operation not permitted`.
The successful workspace run used the following commands in a subshell.
This isolates the runtime directory only. Use a disposable environment for
desktop integration tests. Physical DRM, monitor and tablet acceptance remains
open. See [the hardware backlog](docs/BACKLOG.md).

```sh
(
  export XDG_RUNTIME_DIR="$(mktemp -d)" BLOOD_CC=clang-19 BLOOD_JOBS=1
  unset WAYLAND_DISPLAY DISPLAY
  blood check && blood test
)
```

## Migration phases

1. **Native bindings.** Establish typed native handles, nullable arguments,
   callbacks and destruction through a working protocol. Check ABI layout
   against installed headers. Inventory retained pointers and reentrancy.
2. **Utilities.** Migrate text handling, IPC and small protocols. Preserve
   malformed input behavior, errno distinctions and nonblocking operation.
3. **State and ownership.** Move clipboard, drag, input, surfaces and buffers
   into typed Blood state. Exercise destruction in every reachable phase,
   including stale references, cancellation and repeated completion.
4. **Backends.** Replace X11 and Wayland dispatch, rendering, DMA-BUF and
   DRM incrementally. Compare observable events, allocations and frame times.
   Run nested and physical seat tests before retiring native paths.
5. **Remove glue.** Generate protocol bindings from XML, remove obsolete
   sources and link entries, and document each remaining unsafe operation
   with its lifetime and aliasing assumptions. Keep independent native clients
   where they exercise interoperability.

## Evidence required for each migration

Run blood check and blood test, then native release tests exercising the
changed boundary. Compare against independent expectations or captured traces.
For bugs, add a reproducer and record the intentional behavior change. Keep
the executable transition function shared with the model. Record finite
bounds and unmodeled behavior explicitly. Passing a model does not prove
that a callback supplies valid pointers or that a driver releases a buffer.

## Migration evidence

Run `python3 scripts/audit_native.py` from the checkout to repeat the count.
It includes the embedded generated pair wayland_protocols.c and .h with
the scanner output. A zero count of explicit std.Unsafe references still
leaves every foreign call and callback ABI in the trusted boundary.

- Transient seats use the owner resource's destructor to release the global.
  Bound seats retain no back pointer. The native lifecycle and adversarial
  tests cover removal while a client still owns the inert seat.
- Both rasterizers use backend/raster_text.blood. Invalid UTF-8 consumes
  one byte. The bounded miss cache rejects invalid counts before indexing.
- IPC stale socket checks now use Linux statx and a nonblocking connect in
  ipc/ipc_socket.blood. The two identity checks narrow the race with a
  replacement. They cannot make a pathname unlink atomic with the check.
- Selection and drag callbacks default to Blood even during startup.
  The [offer model](instantwm/backend/drag_offer_tests.blood) explores
  three phases under leave, drop, source destruction and finish. Separate
  tests cover 256 combinations of source mask, target mask and preference.
  Native clients release an offer early or bind late and finish after the
  drop. C still holds source and focus pointers. The model excludes object
  identity, client disconnect order and concurrent offers.
- RandR apply uses current root geometry, grows the framebuffer before
  configuring CRTCs and delays shrinking until afterwards. Xvfb exercises
  native apply. Real monitor changes still require hardware acceptance.
- Gamma input reads into a temporary Blood array. Only complete ramps
  reach the renderer. Blood owns the single control slot and restore decision;
  the native test exercises competing owners, rejected control destruction,
  invalid reads on active owners, single identity restore, reacquisition and
  an invalid file size. The model excludes live pointer identity and libwayland
  disconnect timing.
- Security-context metadata/commit state is a Blood bitmask transition. The C
  host still owns metadata strings, listener fds, event sources and accepted
  client lists; the native tests cover duplicate/oversized metadata, repeated
  commit, invalid listen fd and empty-metadata commit. Listener lifetime and
  fd ownership remain outside the model.
- DRM lease request validation and lease finish/revoke flags are Blood
  transitions with native clients checking protocol errors, withdrawn
  submission and denial. Kernel lease creation/revocation and connector
  resources remain C calls; the lifecycle model excludes real driver timing.
- Output configuration validates all heads before applying any; failed and
  test configurations leave host state unchanged. The native test checks an
  earlier valid head is not applied when a later head is invalid. Host window
  resync/broadcast side effects remain C.
- Foreign-toplevel handles, pointer gestures, xdg-activation token resources,
  keyboard focus precedence and Wayland props flags use shared Blood
  transitions and finite models; native tests exercise real protocol clients.
- Toplevel icons, pointer constraints, ext-workspace, image capture,
  layer-shell/session-lock/idle/screencopy, region subtraction, viewport and
  commit timestamps have Blood transitions/models. Ext-workspace fixed
  out-of-range sync replacement and out-of-range desktop shift bugs.
- Tablet translation runs in Blood. Native client tests check negative slider
  values and ring direction. The device itself has not been exercised here.

## Generated events and remaining work

Run `python3 scripts/generate_wayland_events.py --check` to compare committed
Blood bindings against the installed transient-seat XML and the bundled
gamma XML. The generator handles v1 events with zero arguments or one uint.
WireUint provides native-order storage aligned for one wl_argument. It cannot
represent an argument array. The synchronous call must finish before the
argument storage expires. Run `python3 scripts/check_wayland_protocols.py`
separately for the compiled C descriptors.

The shared Blood release callback handles requests that only destroy their
resource. The underlying destructor can run synchronously. The callback
makes no further use of that resource. C still supplies static dispatch
tables, resource-specific teardown and generated descriptors.

All five phases remain open. The largest areas left are DRM/KMS, XWayland,
surface and child lifetimes, renderer and buffer ownership, desktop extensions
and input. A complete migration also needs event bindings for arrays, strings,
objects and descriptors, plus a replacement for the C request tables.
Independent native clients remain useful for checking the wire behavior.

## Worked example

A toplevel can lose its drawable flag during attach, before the next commit.
The host records whether content was previously committed and holds a pending
null attachment across FIFO or timer delays. Blood's `toplevel_commit_plan`
decides whether to request mapping, expose content or withdraw the window.
The C side executes those actions against live resources.

The [lifecycle model](instantwm/backend/wayland_lifecycle_tests.blood)
explores five phases under commit, attach, detach, show and hide operations.
It checks the resulting phase against independent expectations. The native
trace in `wayland_tests.c` also exercises buffer identity, delayed commits and
the stacking list. Comparing two paths that share the same planner can catch
wiring errors, but only the independent expectations check the rule itself.

## Scene targeting

The native pointer, drag and border queries share a reverse walk of live
Wayland lists. The [Blood reference](instantwm/backend/wayland_scene.blood)
assigns each root a paint pass and an order within it. Native tests compare
the two on a grid, including overlapping bars and a popup over a window.
A separate client test in `wayland_subsurface_tests.c` checks child-local
events. The flat snapshot cannot represent child trees or input regions.
Keeping list traversal in the host avoids copying a scene on every motion.

## Delayed commits

Blood's `commit_wait_plan` tracks the FIFO and timer obligations separately.
The host supplies the requested barrier, clock comparison and completion
events. A presentation clears a FIFO wait. A timer callback clears a time
wait. Only the last outstanding condition releases the held attachment.
The native code owns timer handles, synchronized child caches and buffer
references. It keeps a timestamp for the next commit separate from the
active deadline.

The [schedule model](instantwm/backend/wayland_lifecycle_tests.blood)
explores 30 states with two buffer identities, null attachments and both
completion orders. It checks which buffer remains visible during a hold.
Native tests cover first content, superseded attachments, uncommitted
timestamps, synchronized children, popups and teardown. The model does
not simulate kernel fence readiness, reference counts or wall-clock time.

## XWayland policy

The XWM uses Blood defaults for launcher focus, EWMH state decoding,
WM_STATE transitions, property flags and clipboard ownership. Null hook
overrides restore those defaults. The old C rules live in `wayland_tests.c`
as independent references behind the existing `*_fallback` test functions.
The [differential tests](instantwm/backend/xwayland_tests.blood) exercise
both implementations. The host still owns XCB connections, atoms, resource
lifetimes and event delivery.
