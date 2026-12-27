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

## Handoff at 27993a7

All five phases are in progress. The latest inventory counted 36,029 lines in
37 host implementations, 3,027 host header lines, 52,181 generated protocol
lines and 22,898 lines in tests, clients and scripts. There are 42 verification
models and zero explicit `std.Unsafe` references. Start with
`git status --short` and `python3 scripts/audit_native.py`. Use the
[code map](docs/CODEMAP.md) to find the Blood and C sides of each feature. Keep
migrations in small tested commits and include regression tests for any
behavior changes.

Note: several recent migrations added native protocol regression clients
inside production host `.c` files (for example `wayland_desktop.c`,
`wayland_workspace.c`, `wayland_toplevel_icon.c`) to avoid package conflicts.
Moving those test-only clients into `*_tests.c` sources is a pending audit
cleanup; they inflate the host-implementation count and belong in the tracked
tests/tools category.

### Completed in this handoff

- Gamma ownership, security-context metadata/commit, DRM lease request and
  lifecycle, and atomic output-configuration validation moved into Blood with
  finite models (`GammaControlModel`, `SecurityContextModel`,
  `LeaseRequestModel`, `LeaseLifecycleModel`, `OutputConfigModel`). Output
  configuration now validates every head before applying any; failed tests
  leave output state unchanged.
- Foreign-toplevel handle lifecycle (`ForeignHandleModel`), pointer-gesture
  delivery (`GestureModel`), xdg-activation token resources
  (`ActivationTokenModel`), and keyboard focus target precedence
  (`InputTargetModel`) moved into Blood.
- Toplevel-icon object/buffer/pending-applied lifecycle (`ToplevelIconModel`,
  520 states), pointer-constraint lifecycle and region clamping
  (`ConstraintLifecycleModel`), ext-workspace queue/commit/sync policy
  (`WorkspaceProtocolModel`, 7,930 states), and image-capture
  session/frame/cursor policy (`ImageCaptureModel`, 561 states) moved into
  Blood. The workspace extraction fixed out-of-range sync replacement and
  desktop-mask shift bugs.
- Layer-shell pending/validation, session-lock ownership/surfaces/focus,
  idle inhibit/notify transitions and screencopy validation moved into
  `backend/desktop_layers.blood` with `LayerShellModel`, `LockPolicyModel`,
  `IdleNotifierModel` and `ScreencopyFrameModel`.
- wl_region clamping/subtraction (`backend/region.blood`), viewport/commit
  timestamp validation (`ViewportValidationModel`) and Wayland window props
  flags (`WindowPropsModel`) moved into Blood.

### Suggested next change

Continue with the large remaining owners, keeping new native regression
clients in `*_tests.c` sources:

1. Move existing in-file test clients from production host `.c` files into
   `*_tests.c` files (add them to `package.blood` `c_sources` in small
   batches) so the host inventory reflects production code only. Preserve the
   strict `rc == 1` native assertions and keep package/test boundaries clean.
2. Extract XWayland XWM policy from `wayland_xwayland.c`: the XWM
   managed-window lifecycle, `_NET_WM_STATE` / property decoding, launcher
   focus and clipboard bridge already have Blood references in
   `backend/xwayland.blood`. Use `XwlHost`/new callback hooks, share one
   transition function with a finite model, and add native XWayland regressions.
3. Then continue with `wayland_dmabuf.c` / `wayland_render.c` frame and buffer
   ownership, `wayland_touch.c`, `wayland_input.c` seat/focus delivery,
   `wayland_window.c` map/unmap/presentation transitions, and eventually
   `dbus_host.c` / X11 / DRM plumbing via generated or unsafe-documented Blood
   FFI.

### Last validation and environment

Blood 0.0.24 with clang-19 passed `blood check` and the serial workspace
`blood test` at commit `97e63f6` (`picked=1654 executed=1652 passed=1654
failed=0 skipped=0 refused=0 cached=2`). After the subsequent migrations,
`blood check` and focused VM/native suites passed, including:
gamma/rejected-owner restoration, security-context error cases, DRM lease
withdrawn submit, output-config atomic failure, toplevel-icon model/native,
workspace model/native, image-capture model/native, desktop layer/lock/idle/
screencopy model/native, viewport native, pointer-constraint native, and the
113-test native focus selection. `scripts/check_test_boundaries.py` reports
1,691 tests and 42 verification models. Re-run the full workspace suite after
merging pending branches.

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
