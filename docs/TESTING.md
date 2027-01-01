# Test isolation and model coverage

## Choosing checks

Run commands from the checkout root. After a code change, start with
`blood check` and a focused test. For a documentation edit, check the
affected links and examples. A full desktop session adds little there.

| Change | Suggested check |
| --- | --- |
| Pure Blood logic | `scripts/test.sh vm services/portal_prompt.blood` with your source filename |
| Host or protocol behavior | `scripts/test.sh native -k 'clipboard roundtrip'` with your test name |
| Shared backend method | `scripts/check_backend_conformance.py` and the [backend matrix](BACKEND-CONFORMANCE.md) for default methods |
| Nested startup, scaling or rendering | Build the release binaries with `just build` and run `scripts/check_nested_session.sh` |
| Broad changes or release validation | `just test` and `just test-native` for combined coverage |

The runner starts in `instantwm/`, so paths are relative to that package.
Blood selects sibling tests and direct callers for a source file. Add
`--all-reaching` for indirect callers, or pass a test file explicitly.
Use `--list` to check the selection and watch for zero tests picked.
For native C or host edits, target the Blood tests that exercise the host.

## Runner setup

The test runner requires Linux
user namespaces and Bubblewrap. Native runs also require Xvfb, xauth, xrandr and
dbus-run-session. Install xev, xmessage, xterm and xdotool for the full
X11 suite. The runner also accepts these clients from the caller’s PATH.
Fetch the locked Blood packages before the first offline run.

Blood keeps its workspace store and package receipts in the user cache
(`${XDG_CACHE_HOME:-$HOME/.cache}/blood`), so linked worktrees need no
`BLOOD_DB` or checkout marker. `scripts/test.sh` uses that cache by default;
passing `BLOOD_DB=/path/store` selects an explicit store and updates its
marker before invoking Blood. If you relocate the cache with
`BLOOD_CACHE_DIR` (raw `blood` only), make it private (`chmod 700`) and run
`blood pkg fetch --offline` once so a fresh cache gets `package.lock` receipts
(or set `BLOOD_PKG_CACHE` to an existing package cache).

| Command | Scope |
| --- | --- |
| `just test` | VM-compatible tests, including tape fuzzing |
| `just test-native` | Native release suite, including integration and the large models |
| `scripts/test.sh native --tag native` | Native-only unit tests without desktop integrations |
| `just test-integration` | Only tests with live providers |
| `scripts/test.sh native -k 'clipboard roundtrip'` | One native test selected by name |
| `scripts/test.sh vm -k 'approval model'` | One model without a desktop |

Both modes run with private PID, network, IPC and mount namespaces, a fresh
environment, a temporary home and runtime directory, a minimal /dev and a
read-only checkout. The Blood store and compiler cache remain writable and
shared. Use a disposable store and cache for untrusted code. The runner
fails if the sandbox cannot start. It never uses the active Wayland session.
Native tests run serially because they share one private Xvfb display
and one private D-Bus session with desktop service activation disabled. A test can still affect other tests in that run.
Raw `blood test` bypasses the wrapper. If Bubblewrap cannot start in this
environment, run raw tests with a private runtime directory and no display
variables; `--show-output` is native-only and `blood build` needs a package
directory:

```sh
export XDG_RUNTIME_DIR="$(mktemp -d)" BLOOD_CC=clang-19 BLOOD_JOBS=1
unset WAYLAND_DISPLAY DISPLAY BLOOD_DB
blood test --engine vm -k 'approval model'
blood test --release --engine native --show-output -k 'clipboard roundtrip'
```

Run `scripts/check_test_isolation.sh` to probe both environments with
a stand-in compiler. Run `python3 scripts/test_boundaries_test.py` to check
the source guard against valid and invalid test fixtures. `just check`
runs `python3 scripts/check_static.py` (boundary inventory, package layout,
backend conformance, generated ABI/event/keysym/mirror checks, Wayland
protocol-wire checks, X11 offset checks and live-doc path/link checks) before
compiling both packages.
Native C clients live in the workspace `testclients/` test-only package; test
hooks live in `instantwm/**/*_test_hooks.blood` and are excluded from
production builds by the `test_hooks` batch.

The two main selections overlap. Run both for complete coverage. Blood 0.0.30 reports host effects for
`std.cli` parsing, so both binaries’ parser tests run on native. Other host-effect
and large-allocation model explorations that need the native engine still
carry the native tag. The VM tag selects the 13 tape tests unsupported by
native execution. Recheck these choices on toolchain upgrades.

Blood can refuse tests unsupported by the selected engine. Inspect the
failed and refused counts separately. Check that the two engines together
cover every selected test. Native tests that return early for missing
optional programs or hardware count as passes. Use the separate nested
Weston harness for real client startup and display scale changes.

## Filesystem I/O checks

Blood's `std.sys.MemFs()` keeps files in process memory. A kernel trace
cannot count those accesses. Blood's general step and allocation budgets
can catch expensive work indirectly. They do not impose a file access or
byte quota on MemFs.

For a regression test, put `CountFileAccess` after MemFs in the same
`provide` block. Take a snapshot before and after the operation under
test to exclude fixture setup. For example, a warm lookup should leave
the counters unchanged.

```blood
let usage = Shared.new_mutex<FsUsage>(FsUsage.zero())
defer { Shared.release_mutex(move usage) }
let counter = Shared.share(usage)
provide { std.sys.MemFs(), CountFileAccess(move counter) } {
    // Set up the fixture and warm the cache here.
    let before = fs_usage(usage)
    // Repeat the lookup here.
    assert fs_usage(usage) == before
}
```

The layer in `instantwm/fs_usage_tests.blood` counts attempted reads
(`read`, `read_text`, `read_at`), successful read bytes, metadata probes
(`exists`, `stat`), and attempted writes (`write`, `write_all`) with
requested bytes. Other operations pass through uncounted. Run
`scripts/test.sh native -k "icon cache is bounded"` for a concrete budget.
Use `dbg(fs_usage(usage))` with `--show-output` to investigate a change.

For a native process, including one using a tmpfs mount, run
`strace -f -c -e trace=%file,read,write -- COMMAND` for syscall totals.
Replace `-c` with `-s 0 -o "$TMPDIR/io.trace"` to see repeated paths.
Trace the executable directly to exclude compiler and test runner I/O.
Reads and writes also include pipes and sockets.

## FFI call profiling

`@budget` and `CountFileAccess` cannot see work inside shared-library calls.
For native processes, `scripts/ffi-profile.sh` measures it in four layers:

- `scripts/ffi-count.c` is an `LD_PRELOAD` shim counting direct calls from
  the main executable into fontconfig, FreeType, Xft, xkbcommon, X11 pixel
  access (`XGetPixel`/`XPutPixel`), xcb flush, Wayland display calls, EGL and
  GLES2. Library-internal calls between shared libraries are excluded. It also
  totals GL texture upload bytes (`glTexImage2D`/`glTexSubImage2D` with pixel
  data, excluding storage-only allocations) and `glReadPixels` readback bytes.
- Generated `wmwl_field_*` accessors tally get/set/addr/offset/size calls when
  built with `scripts/ffi-cc.sh` (`-DWM_FFI_COUNT`). Production builds compile
  the tally to nothing; `wm_ffi_field_read`/`reset` return zero.
- `strace -c -e trace=%file,read,write` totals file syscalls.
- `perf stat` records cycles, instructions, branches, branch misses and
  cache misses for real cost attribution.

```sh
scripts/ffi-profile.sh
scripts/ffi-profile.sh --save /tmp/ffi-baseline.tsv
scripts/ffi-profile.sh --check /tmp/ffi-baseline.tsv
```

The bar, x11, cursor and GPU workloads each run as a setup pass and a full
pass; reported `*_delta` rows subtract setup so they describe the operation
loop. The GPU passes drive 24 fractional pointer moves over a headless EGL
pbuffer through both the direct DRM buffer-repair path (`gpu`) and the
retained renderer (`gpu_retained`). `gpu_workload.blood` reports repainted
`damage_pixels`, while the shim reports upload/readback bytes, draw calls,
`glFinish`, and texture creation/deletion. Every run enforces the cursor GPU
budget: bounded damage, no uploads/readbacks/`glFinish`/texture churn in the
loop, and at most one draw for the direct path or two (scene pass plus
full-output blit) for the retained path per frame. A full pass with `--check`
fails on any deterministic FFI, symbol, field or syscall count regression
(PMU rows are reported but not gated; they vary with host timing). Baselines
are environment-specific when installed fonts differ.

## Capability audit

| Boundary | Default or substitute | Integration coverage |
| --- | --- | --- |
| Shortcut denial | PortalNotifications.Silent | Scripted menu and private D-Bus requests, no desktop delivery |
| Session discovery | Runtime.new uses DbusRuntime.empty. SessionBus.Desktop is selected at session startup | Explicit DbusHost.open_at connections to test daemons |
| Application actions | Inspect Effect values or use apply_test_effects, whose ApplicationLaunch.Reject fails on a launch | Runtime tests explicitly exercise child environments, tokens and PID tracking |
| Files and environment | MemFs and Env.Fixed for IPC routing and persistence | TempDir for executable fixtures, process I/O and icon lookup |
| Display and input | FakeBackendLive and TextMetrics.Approx | Xvfb, headless Wayland, XWayland and synthetic DRM hooks |
| Time and subprocesses | Fixed clocks, Process.Test and pure controller transitions | Real clocks, pipes and disposable menu, status and wallpaper helpers |
| IPC sockets | Route decoded commands directly | Local socket pairs in the sandbox |

The live runtime path apply_effects_rt intentionally starts processes.
Backend-only tests use dispatch_backend_effects through apply_test_effects.
Keep tests that require std.sys.Host or an extern service tagged
`@tag("integration")`. This is a conservative classification, including
tests that need a host only for cleanup. The source check scans direct
providers, desktop entry points and model declarations. It cannot infer
indirect effects inside C, helpers or subprocesses. Process isolation covers
those paths. The RandR, floating-focus, nested-scale
and nested-session checks start a disposable bus and home. They exercise
the built WM and external clients. Screenshot and hardware scripts have
their own setup and are outside the Blood test runner.

## Verification inventory

Each row names the finite projection and an observation or limitation.
The runner checks that each model has an exploration test and a reachability
assertion. The installed verify package requires a proved verdict for
Spec.explore. Counts alone cannot establish that the projection is complete.

| Model | Transitions and observations | Boundary or remaining gap |
| --- | --- | --- |
| `TagViewModel` | Change views, move clients, toggle sticky and scratch visibility | Finite monitor and client fixture |
| `FocusModel` | Focus stack/activation/view changes, directional overflow across empty and boundary tags (tiled and maximized), visibility and ordering | Backend focus delivery needs native tests |
| `ModeModel` | Placement, fullscreen and maximize restore targets | One client |
| `ConfigureReplyModel` | ConfigureRequest reply geometry/border across every mode presentation | One client and fixed output; native X11/XWayland tests exercise real requests |
| `TitleBorderModel` | Hide and restore either tile, checking borders and work area after requested layout passes | Two normal tiles on one tag, settled geometry only |
| `ScratchpadModel` | Promote, hide, finish slide and restore | Six canonical phases |
| `OutputTopology` | Hotplug, output identity, client geometry and focus | Synthetic monitor snapshots |
| `HookTrackerModel` | Startup silence, empty snapshot retention and ordered hotplug events | Six synthetic topologies |
| `RawMotionModel` | Core-motion suppression window and raw-motion rate limiting | Symbolic millisecond samples |
| `FrameVisibilityModel` | Animation, overview and fullscreen frame selection | Logical frame, no pixel sampling |
| `PointerStackModel` | Pointer targeting across overlapping frames | Finite stacking combinations |
| `HoverModel` | Enter, leave, capture, cursor and border offers | Discrete pointer zones |
| `HoverTopModel` | Top-edge offers over covered and uncovered clients | Fixed geometry |
| `MotionModel` | Animation progression, interruption and completion | Sampled positions and times |
| `TagDragModel` | Press, leave, transfer, release and cancel | Two modeled tag cells |
| `DragModel` | Floating move, resize, release and cursor | Bounded pointer grid |
| `FloatFrameModel` | Late fixed hints, matching and stale size reports, hover band, move handle and edge snap | Two placements and two sizes on one monitor. Native tests cover XDG commits and animation anchors. |
| `TitleDragModel` | Title drag armed/reorder/move phases, reorder targets and click plans | Two pointer thresholds and title/client origins |
| `PointerCaptureModel` | Physical/runtime button tracking, authoritative backend release, CSD move/resize start gate, release/cancel and post-grab race | Two buttons, with/without backend mask, raw EWMH buttons 0/1/3/invalid; X11 pointer query, Wayland host input edges and native drags cover transport details |
| `OverviewCardModel` | Overview card tap, upward-close and cancel gesture transitions | Two thresholds and pointer offsets |
| `HotCornerModel` | Top-right hot-corner latch, startup silence, monitor jump and rearm | Two monitor ids and four zone classes |
| `BottomBarGestureModel` | Bottom-bar swipe direction latch and click/hold/wrap resolution | Two thresholds and pointer grid |
| `SidebarSwipeModel` | Sidebar threshold steps, residual bound and cumulative anchor invariant | Two thresholds and five pointer samples |
| `EventParity` | Translate shared host events into backend events | Excludes backend-specific events |
| `InputSerialModel` | Interaction-serial push/lookup/take, kind refresh and client isolation | Four serial/client slots; production capacity/eviction direct-tested |
| `DockModel` | Attach, remove, replace, reprobe and import failure | Device labels, no physical scanout |
| `ParamsModel` | Add DMA-BUF planes and validate creation errors | Plane membership, no actual imports |
| `KeyLifecycle` | Press, repeat, consume, focus loss and release | One key history |
| `SurfaceLifecycle` | Attach, map, hide, withdraw and remap | Host action bits checked against phases |
| `OfferModel` | Drag offer leave, drop, source loss and finish | Three phases, one recipient and independent transfer rights |
| `GammaControlModel` | Request, publish, invalid read and destroy across two client controls | One output, rejections, stale destroys and single identity restore; live resources/table memory now in Blood FFI host |
| `SecurityContextModel` | Metadata setters, duplicate errors, commit and late setters | One context with fixed fields; listener fds and accepted clients are Blood FFI host records |
| `LeaseRequestModel` | Device checks, duplicate ids, capacity and withdrawn connector submit | Two connector slots, fixed device ids; kernel lease creation stays outside the model in the DRM host |
| `LeaseLifecycleModel` | Grant, deny, seat-loss revoke and destroy actions | Granted flag and nonzero lessee id; no kernel call timing |
| `OutputConfigModel` | Valid, invalid, disable and test head configurations | Six head patterns, one output state; host resource sync lives in the Blood FFI host |
| `ForeignHandleModel` | Announce, props, state, unmap, manager teardown and destroy | Two manager slots per surface; live wl_resource lifetime lives in the Blood FFI host |
| `GestureModel` | Pointer gesture kind, version, focus and client ownership | One gesture object; parent/libinput forwarding is Blood host code in `backend/wayland/input/gestures.blood`; live protocol resources/proxies/serials/wire args stay outside model |
| `ActivationTokenModel` | Setters, commit, repeated commit and late setters | One token resource; ring slots and focus delivery live in the Blood FFI hosts |
| `ToplevelIconModel` | Icon immutability, buffer validation, slot replacement, commit sync and clear | One icon object/surface, capacity 2; live buffer pointers and pixels live in the Blood FFI host |
| `ConstraintLifecycleModel` | Activate, deactivate, surface loss and oneshot/persistent lifetimes | One constraint with region clamping tested directly; live pointer/surface live in the Blood FFI host |
| `WorkspaceProtocolModel` | Request queue, commit batches, create/remove, active fallback and sync | Two items/actions, bounded seq; strings and resource lifetimes live in the Blood FFI host |
| `ImageCaptureModel` | Session source/constraints, frame reuse/attach/capture/complete and cursor lifecycle | One capture or cursor session, fixed buffer descriptors; GL/pixel/resource lifetimes live in the Blood FFI host |
| `ViewportValidationModel` | Viewport source/destination/buffer error order | One surface state; live wl_resource and buffer contents live in the Blood FFI host |
| `LayerShellModel` | set_layer pending, commit, same-layer, invalid-layer, clear and get_layer_surface validation | Four layers, one pending slot and eight validation patterns; live wl_resource pointers live in the Blood FFI hosts |
| `LockPolicyModel` | Lock request/refusal, release, lock-surface add/remove/gone, focus precedence and teardown | Two lock tokens and surface ids, one output surface slot; pointer identity and protocol errors live in the Blood FFI hosts |
| `IdleNotifierModel` | Create, activity, timeout, inhibit/uninhibit and disable transitions | Two inhibitor resources and one notification with symbolic 50/200 ms clock; timers and wire sends live in the Blood FFI hosts |
| `ScreencopyFrameModel` | Copy transition, buffer format/size rejection and already-used refusal | One frame used flag plus valid/invalid buffer result; region clamping tested directly; shm/GL lives in the Blood FFI host |
| `InputTargetModel` | Lock, popup, layer, XWayland and focused keyboard target precedence | Seven availability bits; live pointer resolution in `backend/wayland/input/input_host.blood` via generated accessors |
| `WindowPropsModel` | Mapped, configured, fullscreen, maximized, transient, activated and dialog flags | Eight predicates; dimensions and string copies live in the Blood FFI hosts |
| `WindowVisibilityModel` | Map, unmap, presentation hide/show and minimize transitions with stack/expose/focus actions | Six state bits; buffers, lists, configure/event wire sends live in the Blood FFI hosts |
| `SurfaceRoleModel` | Xdg surface/toplevel/popup/subsurface/input-popup/cursor role events, layer/lock conflict checks and role destroy reset | Seven roles, resource-presence flags, bounded parent roles/layer values; live `wl_resource`/client identity live in `backend/wayland/surface/surface_host.blood`/`backend/wayland/surface/xdg_host.blood` FFI hosts |
| `SurfacePendingModel` | Geometry/input staging, invalid geometry rejection and commit latch | One canonical geometry, four input pending shapes; rectangle storage and region arrays live in `backend/wayland/surface/surface_host.blood`/`BLOOD_SLOT_SURFACE` |
| `SurfaceTransformModel` | Toplevel immediate vs subsurface double-buffered transform/scale and clamping | Transforms 0/1/8, scales -3/0/1/2/70000; renderer lives in `backend/wayland/render/render_host.blood` |
| `SubsurfaceModel` | Sync cache record/load, desync apply, parent commit flush, newer pending preservation and position ordering | One child cache slot, two sync modes, two content versions; wl_lists, buffer tokens and delegated viewport/fifo state run in `backend/wayland/surface/surface_host.blood` |
| `LayerPlacementModel` | Anchor/margin placement and resolved sizes over 11 placement and 8 resolve patterns | Fixed 320x240/zero output cases and extreme int32 patterns; bar avoidance lives in the Blood FFI host |
| `SurfaceApplyModel` | Popup input/normal first-configure/insert, layer configure/map/unmap and lock resize action masks | All 128 popup, 8 layer and 2 lock input patterns; resources, lists and wire sends run in `backend/wayland/surface/surface_host.blood`/`backend/wayland/desktop/desktop_host.blood`/`backend/wayland/surface/xdg_host.blood` |
| `SurfaceTeardownModel` | Parent destruction cleanup, repeated destroy emission and final teardown clearing stale cache/staged/buffers/parent/lock state | One surface and eight presence flags; pointer release and list splicing run in `backend/wayland/surface/surface_host.blood` |
| `SurfaceHoldModel` | Attach/ext-hold swap/pending-detach/drop-held/arm-release and release-pending decisions | 32 hold and 16 release input patterns; buffer references and busy counts run in `backend/wayland/surface/surface_host.blood` and host buffer helpers |
| `XwlAssociationModel` | Serial staging, stale/zero serial rejection, surface bind/id/show/place/overlay and detach/rebind | One window/surface, three serial choices, six policy contexts; live wl_surface pointers are `BLOOD_SLOT_XWAYLAND` host records in `backend/x11/xwayland_host.blood` |
| `XwlLifecycleModel` | Create, map/remap, unmap, destroy, stop, configure decisions and WM_STATE write ordering | One window, `ignore_unmap` bounded at 2; xcb calls, server errors and process teardown run in `backend/x11/xwayland_host.blood` |
| `XwlClipboardModel` | Wayland notify, X11 owner polling, push/clear, pending flags and timer scheduling | One clipboard bridge, synthetic owner xids; clipboard bytes, fds, X11 convert/serve calls run in `backend/x11/xwayland_host.blood` |
| `DmabufParamsModel` | Plane add/duplicate/index/out-of-range, create validation order, modifier agreement, failed/successful create, immediate variants and reuse; 94 states | One params object, plane mask/count 0..4 and 1 modifier bit per plane; live fds, metadata arrays, resource/allocation failure handled in the Blood FFI host and allocator |
| `DmabufFeedbackModel` | Feedback table patterns, entries/scanout counts, index arrays, main/scanout device plan, bind version gating; 80 states | Four fixed table patterns, main/scanout presence, versions 1..4; memfd/mmap failures, wire sends and device ids handled in Blood FFI host |
| `DmabufProbeModel` | EGL extension probe action, wl_drm bind version/capability/format gating and prime-buffer error/reject/create with plane count; 48 states | Extension booleans, bind version 1/2, import_ok, count 0..2 and 10 prime patterns; EGL/DRM/libdrm calls via direct FFI |
| `DmabufSyncModel` | Live/dead surface, get_surface conflicts/inert create, point staging/replacement, commit errors/held commits/supersede, presentation, reset, syncobj destroy, stale no-ops, pump readiness/fallback; 584 states | One syncobj token 0/1, handles -1/1, fixed point values, commit flag combinations and pump inputs; real resources/fds/ioctls/timing/wire events handled in Blood FFI host |
| `DbusDispatchModel` | Queue admission for calls/signals, gate for Peer.Ping/callback/ignore, pop and bounded dispatch drain | Queue cap 2 in model and production cap 64 boundaries direct-tested; live libdbus connections/messages and wire replies are Blood FFI host records |
| `DbusParseModel` | Basic wire kind classification/matching, object-path validation, name error/reply result mapping | Seven wire kinds, 12 path patterns and fixed reply codes; libdbus iterators and name calls live in the Blood FFI hosts |
| `DbusCopyModel` | Bounded NUL-terminated text copy lengths for source length and output capacity | Source/capacity 0..4 in model plus production boundaries direct-tested; buffer writes live in the Blood FFI hosts |
| `DbusPortalRequestModel` | Client portal pending create/bind request begin, failure, late token mismatch and response classification | Three pending kinds and boolean token/code/session cases; response wire parsing and portal calls stay in the Blood FFI host |
| `TabletLifecycleModel` | Object init/announce/done/remove, seat-bind eligibility and duplicate binding; descriptor plans, version clamps and fixed capacities direct-tested | One generic object with used/announced/removed bits and fixed table limits; live wl_resource/wl_client pointers, wl_lists and wire sends live in `backend/wayland/tablet/tablet_host.blood` FFI host |
| `TabletToolModel` | Proximity begin/motion/focus switch/leave, down/up/events, parent pending, focus/resource loss and removal | One tool, two client/surface tokens, tablet index fixed at 0; coordinates, serials and wire sends live in `backend/wayland/tablet/tablet_host.blood` FFI host |
| `TabletPadModel` | Focus enter/leave/loss, buttons/modes, ring/strip duplicate source and stop, dial zero-delta rejection and removal | One pad, two focus tokens, ring sources 1/2, strip source 1, dial deltas 0/±120; libinput devices live in `backend/drm/drm_host_impl.blood`, protocol group-button storage and wire sends live in `backend/wayland/tablet/tablet_host.blood` |
| `TabletCursorModel` | Proximity/serial/owner/role/other-tool/pointer-current gating plus clear/remove | One tool, eight fixed cursor patterns, serials 0..2; live surface role assignment, protocol error delivery and cursor rendering/unmap run through `backend/wayland/tablet/tablet_host.blood` host hooks |
| `RenderProjectionModel` | Output transform/scale, contain/cover mirror fit, base clip and scissor clipping across 13 projection configs | Independent transform/clip reference and round-trip checks; live GL/viewport/pixels are `BLOOD_SLOT_RENDER` host state in `backend/wayland/render/render_host.blood` |
| `RenderFrameModel` | Host frame gate/timeout, present dirty transition, acquire retry and buffer-release decisions across 32 state patterns | Symbolic clocks and one surface release token; wire callbacks, FIFO and syncobj readiness run in `backend/wayland/render/render_host.blood`/`backend/wayland/surface/dmabuf_host.blood` |
| `RenderSurfaceModel` | Buffer transform/scale/viewporter size and UV crop, draw-mode/shm sampling, capture clip and blend/ordering probes | 144 surface-state combinations plus stateless probe tables; GL textures, uploads, pixels and live lists run in `backend/wayland/render/render_host.blood` |
| `OutputManagementModel` | Head patterns, one/two heads, apply/test reconcile, state fields and broadcast/action gating | Six head patterns, fixed 800x600 output state; live resources, lists, malloc failure and wire sends are Blood FFI host records |
| `OutputApplyModel` | Normalize width/height/refresh, legacy/milli scale rounding, transform clamp, rejection and changed gating over 10 request patterns | Fixed 320x240/60000/1x starting state; host sync/window resize/wire state runs in `backend/wayland/output/output_host.blood`/`backend/wayland/output/output_registry.blood` |
| `OutputPowerModel` | OFF/ON/invalid mode transition, action bits and mode reporting | Two on/off states and modes 0..2; protocol errors, wire sends and black render run in `backend/wayland/output/output_host.blood`/`backend/wayland/render/render_host.blood` |
| `BarSlotModel` | Slot create/remove/reuse and full-table rejection at capacity 2 | Count 0..2 and two dead bits; allocation failure, pixel memory, ids and dirty flag live in `backend/wayland/render/bar_host.blood`/`backend/common/window_host.blood` |
| `BarWindowModel` | Configure/map/unmap/remove wants, active size, mapped/dead flags and action bits | Dimensions {0,2}, fixed configure position; pixel free/texture clear/dirty execution runs in `backend/wayland/render/bar_host.blood`/`backend/common/window_host.blood`/renderer |
| `BarDrawModel` | Draw buffer realloc sizing, wants and active geometry for mapped/unmapped starting states | Dimensions {0,2}, allocation assumed successful; calloc failure, zeroing and pixel memory run in `backend/wayland/render/bar_host.blood` |
| `BarClipModel` | Fill opaque/blend/transparent, negative/overflow clip, image validation/offscreen and glyph clip plans | Fixed 4x4 bar and 9 patterns; per-pixel blend/coverage loops, real font bitmaps and memory run in `backend/wayland/render/bar_host.blood` |
| `CompatVersionModel` | Resource bind version clamps for requested 0..3 and max 1..2 | Clamp arithmetic only; libwayland global/interface validation and wire behavior run in `backend/wayland/protocol/extra_host.blood` |
| `FractionalPlanModel` | Preferred-scale source/value and fractional-scale duplicate-object check across four patterns | Fixed scale/hook patterns and surface-existing bits; hook callback overrides, resource lifetime and sends run in `backend/wayland/protocol/extra_host.blood`/`backend/wayland/hostwin/hostwin_host.blood` |
| `CompatActivationRingModel` | Ring slot index, wrap and counter reservation across fixed next/counter patterns at capacity 2 | Four patterns; real 64-slot token storage, strings, expiry/virtual-time pruning, wire sends and focus run in `backend/wayland/protocol/extra_host.blood` and the core host bridge |
| `X11HostEventModel` | Property mirror categories, cleanup names and resource ownership patterns | Atom intern/cache strings and XCB event pump run in `backend/x11/x11_core_host.blood` |
| `X11WindowPolicyModel` | Bounded ConfigureWindow clamps, visibility park/clamp patterns, mask suppression | XCB requests/replies run in `backend/x11/x11_window_host.blood` |
| `X11InputPolicyModel` | Keysym offset bounds, lock-mask dedupe, cursor-name table | Keymap storage, grabs and cursor loading run in `backend/x11/x11_input_host.blood` |
| `X11DrawPolicyModel` | Finite ARGB premultiply, RGBA bounds and font mask index selections | Glyph metrics, Xft/Fontconfig and pixel blending run in `backend/x11/x11_draw_host.blood` |
| `X11TextClipModel` | Four-glyph clip sequence with advances 0/3/5/7 and clip width 10 | Real font metrics/draw calls run in `backend/x11/x11_draw_host.blood` |
| `X11OutputRecordModel` | Output/RandR field patterns, name truncation and free-CRTC selection | Live RandR replies/records run in `backend/x11/x11_randr_host.blood` |
| `X11LidCacheModel` | Symbolic ticks 0/100/499/500/501/700/1000 ms with observed -1/0/1 | UPower D-Bus and real clock run in `backend/x11/x11_randr_host.blood` via libdbus FFI |
| `X11TrayBridgeModel` | Two bars, y buckets, target 0/1/2/3, mapped/enable/spacing transitions | XCB tray requests, embedded icon model and event pump run in `backend/x11/x11_tray_host.blood`/`backend/x11/x11_core_host.blood` |
| `DrmTouchConfigModel` | Touch rules/outputs snapshot begin, chunk, commit, overflow, malformed payload rejection, preservation and stage reset | Fixed small payloads and 24-byte projected staging cap; full transport and hardware libinput extraction live in `backend/drm/drm_host_impl.blood` |
| `DrmRuntimeModel` | VT pause/resume/hotplug coalescing, event take/poll gate, held-key/VT switch/release, pad generation gating, device removal | Two keys, fixed chord, generation 0..2; libseat/libinput/xkb/event queue storage live in `backend/drm/drm_host_impl.blood` |
| `DrmOutputPolicyModel` | Output enable/disable, modeset precheck, render gating, submit blocking, commit plan and reprobe change | Output state only; live KMS/GBM/EGL/page-flip timing and hardware scanout run through `backend/drm/drm_host_impl.blood` FFI |
| `ProtocolBindModel` | Extension protocol version lookup and bind request clamping over 8 known protocols, 2 unknown IDs, requested versions 0..3 | 40 states; libwayland-server rejects versions above the advertised global before the host handler, so the clamp is defensive/direct-tested; live bind resources live in the Blood FFI host |
| `SecurityGlobalFilterModel` | Sandbox toggle and capability checks over the 28 restricted and 10 allowed global names | 2 states; name lookup and global filter attachment now occur in Blood FFI host |
| `WorkspaceNameModel` | Custom-name slot set/clear/reuse/free-slot/slot-0 fallback | 13 states at capacity 2; production capacity 32 checked directly; live name bytes, manager/handle lists and wire sends are Blood FFI host records |
| `ExtensionTextModel` | Workspace ID/number formatting, desktop wrap, embedded-NUL cut, truncation caps and icon-name sizing | 21 states / 20 cases; actual copy buffers and protocol strings live in `backend/wayland/desktop/workspace_host.blood`/`backend/wayland/desktop/desktop_ext_host.blood` |
| `ToplevelIconHostModel` | Manager size advertisement (0/1/2 slots) and applied-buffer first scale-1 selection up to 8 buffers | 12 states; existing `ToplevelIconModel` still covers icon/buffer/pending lifecycle; live snapshots, buffer destroy listeners and pixels are Blood FFI host records |
| `ImageCaptureHostModel` | Target size/rect, cursor scale plan, cursor position, dmabuf probe/format decisions | 42 states across 13 target/rect, 8 scale, 4 position, 8 probe and 8 format cases; live resources/format assembly managed in Blood FFI host; real cursor pixels, GL/EGL/dmabuf copies run in `backend/wayland/render/render_host.blood`/`backend/wayland/surface/dmabuf_host.blood` |
| `SecurityHostModel` | Context create/commit/destroy, listener/client accept/destroy, teardown and 32 fd-validity combinations | 216 states with two active context/listener/client slots and accepted total bounded at 4; live sockets, event sources, fds, metadata bytes and lists are Blood FFI host records in `BLOOD_SLOT_SECURITY` |
| `GammaRampModel` | Ramp init/publish/restore, invalid lengths 0/1537, generation and identity updates | 5 states with normalized generation bound; live table bytes and GL dirty/render live in the Blood host and renderer; output validation uses Blood registry |
| `LeaseDeviceModel` | Device discovery handshake/deferral, connector withdrawal, test-offer capacity and UID allocation | 72 states at capacity 2/UID bound 2; production capacity 4 checked directly; lease lists/resources are Blood FFI host records; hardware connectors, kernel leases and discovery fd run in `backend/drm/drm_host_impl.blood` |
| `InputDispatchModel` | Locked/popup/border/touch flags; pointer route, seat caps, constraint target route (16 states) | Live surfaces/pointers are borrowed handles in `backend/wayland/input/input_host.blood` |
| `ClaimedButtonModel` | Add/take over two slots and three button ids (31 states) | Live button list storage is in `backend/wayland/input/input_host.blood` host state |
| `LayerFocusModel` | 24 ownership patterns × 11 request patterns; reconcile/user/exclusive checks (264 states) | Live layer surfaces/lists are accessed by `backend/wayland/input/input_host.blood` via generated accessors |
| `ClientCursorModel` | Mode 0/1/2, two client slots, surface/focus/owner, serializer/role gates, teardown (30 states) | `wl_surface`/`wl_client` pointers, hotspots, tree effects in `backend/wayland/input/input_host.blood` |
| `AxisPlanModel` | 13 batch patterns × versions 1/5/6/8/9 × factors 0/1/2/-1 (260 states) | Real wire sends/order and `wl_list` walk in `backend/wayland/input/input_host.blood` / `backend/wayland/input/input_ext_host.blood` |
| `ConstraintRegionModel` | Scalar set/null/commit/gone latch fields (13 states) | Region rect arrays and constraint objects are Blood FFI host records |
| `ConstraintActivationModel` | Phase/focus/target/region flags; gate and still-active checks (384 states) | Constraint/window/pointer identity at the Blood FFI host boundary |
| `PointerWarpModel` | Focus/serial/lock gates × coordinate/size patterns (96 states) | Serial history and host pointer storage live in `backend/wayland/input/input_ext_host.blood` |
| `KeyRoutingModel` | Same-target patterns and shortcut-repeat cases (768 states) | Pending key ring, timers, xkb state are `BLOOD_SLOT_INPUT` host records in `backend/wayland/input/input_host.blood` |
| `ShortcutInhibitModel` | Surface liveness, inhibitor count, destroy/surface-gone (4 states) | Inhibitor resources and timing live in `backend/wayland/input/input_ext_host.blood` |
| `HostScaleModel` | Parent output membership and scale selection/commit, output scale validation | Two parent outputs, host-surface bit, one scale slot; live proxies/wire sends live in `backend/wayland/hostwin/hostwin_host.blood` |
| `HostWindowModel` | Host configure sizing/clamping/defaults and close | Nine want-size patterns, 64px clamp/default 1280x720/close-once; EGL resize/wire/event queue live in `backend/wayland/hostwin/hostwin_host.blood` |
| `HostWindowProtocolModel` | Window protocol classification lookup precedence | 32 states (5 availability/precedence bits); live XWM/window tables and pointer lookup live in `backend/x11/xwayland_host.blood`/`backend/common/window_host.blood` |
| `HostSeatModel` | Parent seat capability/device-creation/attach plan | 64 states (3 capability + 3 existing-device bits); `wl_seat` proxies/touch routing live in `backend/wayland/hostwin/hostwin_host.blood` |
| `HostKeyModel` | Host key pre/post event routing gates | 1024 states (8 pre + 2 post bits); XKB/escape lookup, queue/wire sends live in `backend/wayland/hostwin/hostwin_host.blood`/`backend/wayland/input/input_host.blood` |
| `ShortcutRepeatModel` | Shortcut repeat preconditions and action | 4096 states (12 boolean bits); timers/event queue/pending verdict slots live in `backend/wayland/input/input_host.blood` and the core host bridge |
| `HostPointerMotionModel` | Pointer motion routing/coalescing/hover actions | 512 states (9 input bits); live focus, hit testing and event queue run in `backend/wayland/hostwin/hostwin_host.blood`/core host bridge |
| `HostPointerButtonModel` | Pointer-button routing | 32 states (5 input bits); surface hit test, grab tree and pointer sends run in `backend/wayland/hostwin/hostwin_host.blood`/`backend/wayland/input/input_host.blood` |
| `HostCursorModel` | Cursor config/effective style precedence, cache-match and client cursor export eligibility | 21 style + 32 cache + 24 export patterns; xcursor I/O, pixels, EGL/dmabuf probes and cursor surfaces live in `backend/wayland/hostwin/hostwin_host.blood` |
| `LayerHostModel` | Layer set_size clamp, anchor/keyboard validation, margin/exclusive/configure-sent/ack, arrange resolution and configure action | One surface, 320x240 output, 3 size patterns, 2 anchor/keyboard patterns; live resources/lists/buffers/wire sends live in `backend/wayland/desktop/desktop_host.blood`/`backend/wayland/surface/surface_host.blood` |
| `LockSurfaceModel` | Lock-surface configure serial and ack validation | One surface, serials 0/7/8, configured bit; lock ownership/focus covered by `LockPolicyModel`; resources/errors live in `backend/wayland/desktop/desktop_host.blood` |
| `IdleHostModel` | Inhibitor live/unbound surfaces, inhibition mirror, timer arm/disarm/no-hook and timeout gate | Two inhibitor resources, fixed timer probes; timers/wire sends live in `backend/wayland/desktop/desktop_host.blood` |
| `ScreencopyHostModel` | Frame full/region/v2 request plans and copy used/buffer-validation transitions | One frame, fixed 320x240/region inputs; shm reads, GL capture, pixels and timestamps run through `backend/wayland/desktop/desktop_host.blood`/`backend/wayland/render/render_host.blood` |
| `ForeignHostModel` | Ext/wlr handle announce, bind/map filters, props, wlr-only state, output, close, duplicate and manager-gone policy | One toplevel surface, two manager slots; live resources/lists are Blood FFI host records |
| `TransientSeatModel` | Manager/resource/global ownership, publish cookies, v1/v2 bind capability/name plan, inert requests | One manager, two resources/globals, cookies bounded at 2; `wl_global`/`wl_resource` lifetime runs in `backend/wayland/protocol/transient_seat.blood` FFI host |
| `EventQueueModel` | Push other/motion/deferred key, coalesce motion, pop event/key; reserve growth 2→4, ring wrap, order and drop outcome | Capacities 2/4 and two event kinds; production 1024/2048 growth, u32 overflow drop and pending-key coupling covered by direct/native tests; allocation failure in `backend/wayland/core/core_host.blood` |
| `ActivationRingModel` | Tick, mint with/without launch, client commit and prune; slot wrap/overwrite, expiry, token formatting and valid mask | Two slots, clock 0..2, symbolic 1 ms TTL, counter/next bounded ≤3; production 64 slots, 5000 ms TTL and buffer storage live in `backend/wayland/core/core_host.blood` |
| `ActivationConsumeModel` | Activate by token with/without surface event, push ordinary/active events, expire and prune; single-use consume and launch-id selection | Two fixed live tokens, one-byte launch markers, no live wl_surface; surface fallback, token strings, wire sends and protocol errors run in `backend/wayland/core/core_host.blood`/`backend/wayland/protocol/extra_host.blood` |
| `OutputPolicyModel` | 10 mode/transform/scale patterns × client versions 0..7; bind flags, scale/milli/int, transformed/logical size, swaps/invert/transform point | Fixed patterns and float point table; output config wire sends, host-window sync and real compositor formats live in the Blood FFI host |
| `FlushGateModel` | Dirty/sync/display/host bits; flush plan, submit success/failure presentation gate and pump plan | Live submit callback, EGL swap failure, frame pacing and acquire-set re-dirty run in `backend/wayland/core/core_host.blood`/`backend/wayland/render/render_host.blood` |
| `SceneHitModel` | Two overlapping bars, two layers, popup and two toplevels over 9 mapped/buffer bits; bar pick, band sequence, visibility and hit priority | Flat fixed geometry/probe grid; recursive subsurface trees, input regions and border-ring hit run in `backend/wayland/core/core_host.blood`/`backend/wayland/surface/surface_host.blood` (existing wayland_scene native/model tests) |
| `TextInputModel` | Pending/latched text input state, enable/disable/commit serials, focus/surface loss, input-method activate/deactivate/state/commit handshake, stale serials and grab ownership | Two surfaces, commit and done counters bounded at 2, two grab tokens; live pointers, string buffers, keymap fds and pixels are Blood FFI host records |
| `TextInputPeerModel` | Competing text inputs, focus switching/destruction, active handoff and unavailable input-method slot | Two text inputs, two surfaces, done bound 2; client/resource pointers and real event ordering live in the Blood FFI hosts |
| `TextInputPopupModel` | Popup role conflict, role cleanup on destroy/surface loss, visibility/placement and rectangle decisions | One popup surface and seven context patterns; actual surface geometry writes and pixels live in the Blood FFI hosts |
| `DataSelectionModel` | Clipboard/primary owner set, clear, replacement, source destruction, WM write/read and source read routing | Two source tokens, host-live assumed; live pointers, drag offers and wire sends are Blood FFI host records |
| `DataOfferModel` | Drag offer accept, action negotiation, leave/drop end, source loss, finish and destroy-cancel checks | One offer, versions 2/3, finite action patterns; client lifetime and wire error timing stay at the Blood FFI host boundary |
| `DataDeliveryModel` | Device bind plans, focus/refresh/excluded clipboard and primary delivery, WLR v1/v2 primary gate and stale destroyed device | One device slot, kinds 0..3, versions 1/2; live device lists and fd/wire sends are Blood FFI host records |
| `XdgSurfaceModel` | Role creation/conflicts, geometry pending/commit/invalid-size/reset, ack and configure-sent actions | One role slot and geometry patterns; parent roles and positioner validity are fixed patterns; live resources and wire errors run in `backend/wayland/surface/xdg_host.blood` |
| `XdgConfigureSerialModel` | Track, out-of-order consume, duplicate/stale/zero acks and configured flag | Two pending slots, serials 0..3; growable storage/wire events in `backend/wayland/surface/xdg_host.blood` and surface host fields |
| `XdgToplevelRequestModel` | Parent/title/app-id/min/max/configure-record and configure-request actions | Fixed numeric patterns; string copies and events run in `backend/wayland/surface/xdg_host.blood` |
| `XdgToplevelConfigureModel` | Ordered fullscreen/maximized/activated/tiled states, usable-size gating, bounds/caps version gating | Five flags, layout bit, three sizes and versions 1/2/4/5; output bounds values accessed from host records in `backend/wayland/surface/xdg_host.blood` |
| `XdgPositionerModel` | Size/anchor-rect/anchor/gravity/constraint validation and completeness | Default/valid vs invalid patterns; offset/reactive/parent fields direct-tested; host positioner records live in `backend/wayland/surface/xdg_host.blood` |
| `XdgPopupModel` | Configure/reposition checks, destroy/tree membership, grab serial/top/nested/restore/end transitions | Two nested popup tokens and fixed tables; live surface pointers, wire events and focus updates run in `backend/wayland/surface/xdg_host.blood` |
| `ToplevelDragModel` | Attach, start/end, source/surface loss, sync, ack, destroy/resource destroy across one source/drag | One drag/source, offsets 10/20, modes 0..2; live pointers, lists, WM event stack and real geometry live in the Blood FFI host |
| `XdgForeignModel` | Export/import v1/v2, set parent, export/surface revocation, client destroy | One export/import slot; handle strings/counter, multiple imports, resource lifetimes and destination parent clearing live in the Blood FFI host |
| `SurfaceExtCommitModel` | Alpha/content latch, fifo set/wait/barrier, timestamp accept/exists, commit waits, presented, timer before/after | One surface, deadlines 50/200 ns, two wait bits; buffers/refcounts/clocks/timer sources live in the Blood FFI host |
| `TearingHintModel` | Sync/async/invalid hints and resource destroy | One scene-wide last hint; per-surface hints and pacing integration live in the Blood FFI host |
| `PresentationFeedbackModel` | Feedback add, commit discard, present readiness/waits, surface free | Two slots, generation bounded 0..3; wl_list/resources/wire events live in the Blood FFI host |
| `TouchContactModel` | Slot allocation/reuse, focus lock across motion/up, native vs pointer-emulation selection, stale motion, cancel and surface-gone cleanup | Two point slots, three contact ids, two surface ids; live resources, pointer wire events, coordinate conversion and surface hit testing are in `backend/wayland/touch/touch_host.blood` and host exports |
| `TouchPendingModel` | WM pending down, pending-ring FIFO and take mismatch, verdict deliver/consume/capture, pseudo release 251/252, cancel/surface-gone/lock-reset, ring-full drop and other-claimed | One point slot, two contact ids, two-slot ring with one usable entry, WM mode fixed on, symbolic coordinates; full capacities covered by direct and native tests; wire emission and container records live in `backend/wayland/touch/touch_host.blood` |
| `CommitSchedule` | FIFO, timed commits and buffer replacement | Two buffer identities |
| `CommitAttachModel` | Attach/commit buffer replacement, drawable preservation and null withdraw | Three buffer identities, commit/map/unmap cycles |
| `ClientStartup` | Bind, enter, leave, layout, selection updates and withdrawal | One client. Native configure and clipboard roundtrips check wire events and stale offers |
| `ApprovalModel` | Edit, reject conflicts, allow, cancel and late replies | One shortcut. Native D-Bus tests check grants and cancellation |
| `PortalSessionModel` | Create/bind/close session with stale request/handle replies and intent gates | Two request tokens and two session handles |
| `PortalStoreModel` | Per-app and empty-app save generations, stale-save rejection | Two generation values plus payloads; disk durability direct-tested |
| `WallpaperLifecycle` | Queue, coalesce, start, fail, exit and stop | One owner. Native helper tests check signals and reaping |
| `PendingLaunchModel` | Launch TTL boundary, startup-id/pid matching order and one-shot consumption | Two queued entries; production capacity direct-tested |
| `ChildLifecycleModel` | Spawn, exit, poll-reap and shutdown release of tracked fire-and-forget children | Two slots; real child wait/reap and descendant survival covered by native process tests |
| `PendingTmpRuleModel` | One-shot rule timeout boundary, pruning, first-match consumption | Two rules; IPC timeout validation direct-tested |

Unmodeled interactions include concurrent multi-seat clipboard ownership,
arbitrary protocol interleavings, persistence across crashes, and kernel
driver behavior. Layout and parser fuzzing, example tests, native host parity checks
and nested sessions complement the models. When fixing a client regression,
record the event order, add an independent expected observation and exercise
the corresponding host path with a real protocol client.

### Tracing slow DRM frames

Start the direct compositor with `INSTANTWM_TRACE_DRM=1` to log submit
stages taking at least 50 ms to stderr. Each timing line contains the ending
monotonic millisecond timestamp and duration. Compare these with the
client commit and frame callback timestamps. The stages cover scene
drawing, EGL swap, GL completion, GBM front buffer acquisition and KMS
submission. The CPU copy route reports copy and submission together.
Time in the event queue before drawing is outside these measurements.

The same flag logs pointer releases with their evdev button, position and
modifier mask as dequeued by the DRM backend. For a late Ctrl drag (#50),
check for bit 4 on the BTN_LEFT release before comparing tag membership.

#### Measuring terminal row updates (#39)

Inside an otherwise idle direct DRM session, run Foot with a private
client log. Use a fresh directory per run. This command assumes the
checkout root and a display large enough for 36 columns and 10 lines.

```sh
run=$(mktemp -d)
WAYLAND_DEBUG=client foot -o font=DejaVuSansMono:size=10 \
    python3 "$PWD/scripts/terminal_clock.py" --write "$run/writes.csv" 2>"$run/client.log"
grep 'damage_buffer(' "$run/client.log" | head -20
python3 scripts/terminal_clock.py --trace "$run/client.log" --damage 0 119 1280 17
```

Replace the four integers with the recurring x, y, width and height in
your log. Omit `--damage` to include startup, full frames and other
surfaces. The counter starts after seven seconds and writes 100 updates
at 300 ms intervals. Check the CSV for source scheduling gaps. The eight
colored cells encode the counter from most to least significant bit,
with red for one and cyan for zero.

The report pairs each surface's frame requests with its next commit
and matches callback IDs to arrivals on the same connection. It uses
the log timestamps for both ends. The callback payload can use a
different epoch. Use a single client and one run per log. The count
excludes unmatched requests and a damage filter excludes coalesced
updates with different geometry. Only a separate scanout sample can
confirm which states were visible. Keep sampling and GL tracing out of
the latency comparison, and repeat alternating builds in the same VM
configuration. Record the compositor, Mesa version, mode and font.
