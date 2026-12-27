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

## Handoff at 2d4c473

All five phases are in progress. The last inventory counted 33,592 lines in
37 host implementations. Start with `git status --short` and
`python3 scripts/audit_native.py`. Use the [code map](docs/CODEMAP.md)
to find the Blood and C sides of each feature. Keep migrations in small
tested commits and include regression tests for any behavior changes.

### Suggested next change

Finish gamma control ownership. [Blood](instantwm/backend/gamma.blood)
already handles creation requests and table reads. The [C host](instantwm/wayland_gamma.c)
still decides exclusivity, tracks the owner and resets the table on destruction.
It currently has one global control slot. Preserve that scope during extraction.

1. Trace `wmwl_gamma_available`, `wmwl_gamma_claim`, `wmwl_gamma_publish` and
   `gamma_control_resource_destroy`. Separate live resource identity checks
   from the decision to grant, reject, publish or restore the identity ramp.
2. Share a Blood transition function between dispatch and a finite model.
   Exercise two clients, rejected requests, invalid reads, owner disconnect
   and reacquisition. A rejected client's destruction must leave the owner's
   ramp intact. Releasing an active owner must restore identity exactly once.
   Follow the [offer model](instantwm/backend/drag_offer_tests.blood) and
   register new models in [the test inventory](docs/TESTING.md).
3. Exercise the real protocol with
   `scripts/test.sh native -k 'wlr-gamma-control'`. Inspect
   `wmwl_test_gamma` in [the native tests](instantwm/wayland_more_protocol_tests.c)
   for early returns when the host cannot start. Check that the native path
   actually ran before claiming coverage.

### Last validation and environment

Blood 0.0.24 with clang-19 passed `blood check` and
`BLOOD_CC=clang-19 blood build instantwm.main --release -o /tmp/iw-native`.
The serial workspace run passed 1,648 tests including two cached results.
Concurrent runs intermittently failed XWayland root-property and xterm
fullscreen tests. Both passed separately. The cause remains unconfirmed.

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
  reach the renderer. The native test exercises competing owners,
  restoration and an invalid file size.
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
