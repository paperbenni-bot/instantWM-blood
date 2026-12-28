# Moving instantWM to Blood

The long-term goal is zero handwritten production C. Blood should own policy,
protocol state, resource lifetimes, dispatch and backend execution. External
libraries remain dependencies. Track generated code, native test clients and
unsafe Blood separately so moving pointer operations across the ABI cannot
masquerade as a verification gain.

The starting inventory counts physical lines in tracked files, including
comments and embedded tests. There are 34,649 lines in 38 host C files,
3,033 in other headers, 52,181 in generated protocol files and 21,828 in
tests, clients and scripts. See the [earlier audit](../history/C-AUDIT-HISTORY.md)
for historical context.

## Handoff at af30af1

No handwritten production host C remains. All Wayland/XWayland protocol and
backend hosts and all X11 hosts are Blood FFI modules using direct
libwayland/xcb/Xlib/Xft/EGL/GL/DRM/libinput/seat/libdbus/libc bindings, with
C-heap state in `BLOOD_SLOT_*` slots and generated field accessors for the
shared host records. The remaining C sources are generated protocol bindings,
generated ABI glue and independent native test clients; `x11_host.h`,
`wayland_host.h` and `host_text_util.h` remain shared ABI/contract headers for
those clients and the generated accessors.

Current inventory from `python3 scripts/audit_native.py`:

- 0 production host implementation C files (started at 38 files / 34,649 lines)
- 4 host/protocol header files, 3,482 lines
- 2 generated ABI glue C files, 8,306 lines (plus the generated Blood
  `generated/wayland_host_fields_generated.blood` accessors)
- 136 generated protocol C/header files, 52,181 lines
- 31 test/client/tool C files, 40,312 lines
- 44 Blood host modules, ~89,300 lines, plus shared ABI modules
  `backend/common/host_abi.blood`, `backend/x11/x11_host_abi.blood` and
  `backend/x11/xcb_host_abi.blood`
- 1,934 tests, 570 integration tests, 92 native-only units, 13 VM-only units
  and 149 verification models
- 3,157 explicit `std.Unsafe` references across the Blood FFI hosts, confined to
  documented pointer/field/list/GL/DRM/ffi callback boundaries

`scripts/generate_host_fields.py --check`, `scripts/generate_wmwl_state.py
--check` and `scripts/generate_wayland_events.py --check` pass;
`scripts/check_wayland_protocols.py` verifies 138 interfaces and 603 messages;
and `scripts/check_backend_conformance.py` passes `36 methods x 3 stacks`.

### Completed migration wave

- Ported every production host to Blood FFI: transient seats, gamma, pointer
  gestures, security-context, DRM leases, D-Bus, ext-workspace, foreign
  toplevels, output management/power, toplevel icons, compatibility globals,
  full window ABI, text-input, input extensions, desktop extensions, image
  capture, data device, tablet-v2, touch, input, DMA-BUF/wl_drm/syncobj,
  xdg-shell, surface/compositor/region, bar, renderer/shm, XWayland, DRM/KMS,
  parent hostwin, all six X11 hosts and the Wayland core host.
- Added direct FFI/shared ABI infrastructure: `backend/wayland/wayland_ffi.blood`,
  generated host-field accessors, per-process `wmwl_blood_state` slots, and
  shared canonical mirrors/helpers in `backend/common/host_abi.blood`, `backend/x11/x11_host_abi.blood`
  and `backend/x11/xcb_host_abi.blood`.
- Added focused VM/native host tests for each port wave and kept all native
  protocol regression clients in dedicated `*_tests.c` files.
- Deduplicated ABI mirrors and FFI plumbing after the ports: removed duplicate
  WmHost/xcb/D-Bus mirrors, 23 scalar boxes, repeated integer/fixed-point
  conversions and 27 redundant nested provider wrappers; trimmed the package
  FFI symbol allowlist from 425 to 333 entries (no duplicates or
  wildcard-covered literals) and fixed stale conformance/header/docs notes.

### Earlier policy-extraction wave (4a8b1e1)

The earlier policy extraction moved host-independent decisions into finite
models: DMA-BUF/explicit-sync (`backend/wayland/dmabuf_policy.blood`), D-Bus queue/portal
policy (`backend/common/dbus_policy.blood`, `services/dbus_runtime.blood`), tablet lifecycle/proximity/
pad (`backend/wayland/tablet_state.blood`), renderer projection/frame policy
(`backend/wayland/render_policy.blood`), core event/activation/flush policy
(`backend/wayland/wayland_core_policy.blood`), output/bar/compat policy (`backend/wayland/bar_policy.blood`,
`backend/wayland/ext_compat.blood`), DRM runtime/host policy (`backend/drm/drm_host_policy.blood`),
extension host policy (`backend/wayland/extension_host_policy.blood`), input host policy
(`backend/wayland/input_host_policy.blood`), X11 policy (`backend/x11/x11_host_policy.blood`), parent host
policy (`backend/wayland/hostwin_policy.blood`) and desktop host policy
(`backend/wayland/desktop_host_policy.blood`). Native regression clients were split into
`*_tests.c` files and `host_text_util.c` was removed.

### Remaining follow-up

Physical hardware paths still need dedicated acceptance: real DRM/KMS scanout,
VT/seat switches, libinput tablet/touch devices, nested parent seat input,
multi-output hotplug, monitor CRTC changes and kernel DRM leases. Functional
coverage on this machine is headless/Xvfb/native-protocol tests plus synthetic
host hooks; `docs/BACKLOG.md` tracks the hardware backlog. The C ABI contract
headers and generated glue remain tracked separately because they describe the
boundary rather than implementation logic.

### Last validation and environment

Blood 0.0.25 with clang-19 at master `af30af1`: `blood check` passed and the
full workspace `blood test` passed (`picked=1934 executed=1934 passed=1934
failed=0 skipped=0 refused=0`). Focused native Wayland runs passed 364/364 with
one expected VM-only refusal; Xvfb native X11 host tests passed 164/164 under `xvfb-run`.
Re-run after any follow-up change.

Prefer the [sandboxed runners](../../TESTING.md). On this machine Bubblewrap
0.8.0 failed with `loopback: Failed RTM_NEWADDR: Operation not permitted`.
The successful workspace run used the following commands in a subshell.
This isolates the runtime directory only. Use a disposable environment for
desktop integration tests. Physical DRM, monitor and tablet acceptance remains
open. See [the hardware backlog](../../BACKLOG.md).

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
It includes the embedded generated pair protocols/wayland_protocols.c and .h with
the scanner output. A zero count of explicit std.Unsafe references still
leaves every foreign call and callback ABI in the trusted boundary.

- Transient seats use the owner resource's destructor to release the global.
  Bound seats retain no back pointer. The native lifecycle and adversarial
  tests cover removal while a client still owns the inert seat.
- Both rasterizers use backend/wayland/raster_text.blood. Invalid UTF-8 consumes
  one byte. The bounded miss cache rejects invalid counts before indexing.
- IPC stale socket checks now use Linux statx and a nonblocking connect in
  ipc/ipc_socket.blood. The two identity checks narrow the race with a
  replacement. They cannot make a pathname unlink atomic with the check.
- Selection and drag callbacks default to Blood even during startup.
  The [offer model](../../../instantwm/backend/wayland/drag_offer_tests.blood) explores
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
makes no further use of that resource. Blood FFI hosts now allocate their
dispatch tables in C-heap `BLOOD_SLOT_*` state and use generated protocol
descriptors and direct libwayland calls; independent native clients remain in
`*_tests.c` to check wire behavior.

The production host C migration is complete. Remaining follow-up is the
hardware acceptance backlog (physical DRM/KMS, seat/VT, libinput, nested parent
seat input and real multi-output changes) plus optional cleanup of the shared
C ABI contract headers and generated glue. Coverage of asynchronous disconnect
timing, live server error paths and external library behavior remains a trusted
FFI boundary rather than a finite-model proof.

## Worked example

A toplevel can lose its drawable flag during attach, before the next commit.
The host records whether content was previously committed and holds a pending
null attachment across FIFO or timer delays. Blood's `toplevel_commit_plan`
decides whether to request mapping, expose content or withdraw the window.
The Blood FFI host executes those actions against live resources.

The [lifecycle model](../../../instantwm/backend/wayland/wayland_lifecycle_tests.blood)
explores five phases under commit, attach, detach, show and hide operations.
It checks the resulting phase against independent expectations. The native
trace in `wayland_tests.c` also exercises buffer identity, delayed commits and
the stacking list. Comparing two paths that share the same planner can catch
wiring errors, but only the independent expectations check the rule itself.

## Scene targeting

The native pointer, drag and border queries share a reverse walk of live
Wayland lists. The [Blood reference](../../../instantwm/backend/wayland/wayland_scene.blood)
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

The [schedule model](../../../instantwm/backend/wayland/wayland_lifecycle_tests.blood)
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
The [differential tests](../../../instantwm/backend/x11/xwayland_tests.blood) exercise
both implementations. The host still owns XCB connections, atoms, resource
lifetimes and event delivery.
