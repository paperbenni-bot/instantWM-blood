# Code map: instantWM Blood port

This is the jump table for humans and agents. It maps files to
responsibilities, shows the event/effect flow and host boundaries, and lists
recipes for common changes. It does not repeat the feature matrix (`STATUS.md`),
parity notes (`docs/architecture/PARITY.md`), protocol notes (`docs/architecture/PROTOCOLS.md`), C host audit
(`docs/audits/C-AUDIT.md`), or debt list (`docs/notes/TECH-DEBT.md`).

## 1. Repository layout

```
instantWM-blood/
  README.md, STATUS.md, AGENTS.md   entry docs, current status, agent notes
  docs/                             living docs, audits, notes, history (docs/README.md)
    CODEMAP.md                      this map
    TESTING.md, BACKLOG.md, BACKEND-CONFORMANCE.md
    architecture/                   PARITY.md, PROTOCOLS.md
    audits/                         DX/readability/C/parity audits, adversarial + QA reports
    notes/                          TECH-DEBT.md, perf notes, client investigations
    history/                        dated snapshots (not maintained)
  instantwm/                        Blood WM package (entry: instantwm.main)
    main.blood                      CLI dispatch: help/version/actions/config, pick backend
    logging.blood                   INSTANTWM_LOG leveled stderr logger
    session.blood                   backend session constructors (x11/nested/drm) + shared loop setup
    config_load.blood               config root + include tree loading
    x11_host.h, wayland_host.h      shared C ABI contracts + @repr(C) host wire structs
    wayland_protocols_extra.h       private interface for the extra compatibility Wayland globals
    core/                           value types, model, session state, keyboard
    layout/                         split tree, presets, layout commands, insertion targets, arrange
    wm/                             actions, focus, tags, rules, manage, floating, overview, menus, desktop
    config/                         effective config, TOML decode, runtime key get/set, default keybinds
    runtime/                        event loop, Backend/TextMetrics services, mouse/hover/drag policy, menu process
    services/                       D-Bus, SNI tray, GlobalShortcuts portal, wallpaper helper
    ui/                             bar scene + runtime bridge, paint list, status source, tray menu model
    ipc/                            JSON IPC types + query handler, Unix-socket server, instantwmctl client
    systray/                        freedesktop icon theme lookup
    backend/
      common/                       shared FFI/window ABI, monitor policy, selection, dbus host, parity tests
      x11/                          X11 Backend + hosts, XWayland, XEmbed tray, adversarial tests
      wayland/                      Wayland compositor/protocol hosts, nested host window, policies
      drm/                          DRM/KMS direct session backend, lease/route policy
    protocols/                      vendored/generated Wayland protocol .xml/.c/.h bindings (+ embedded tables)
    generated/                      generated ABI/state/event C and Blood files
    *_tests.blood                   tests beside the code; fixtures in test_fixtures_tests.blood
    bench/                          microbenchmarks + round-trip tests (see bench/README.md)
    fuzz/                           property/fuzz-style stress tests (VM)
  testclients/                      test-only workspace package: native *_tests.c clients + adv_x11.c
  ctl/                              instantwmctl package (entry ctl.main -> instantwm.ctl_main)
  scripts/                          checks, generators, test runner, screenshot harness, benchmarks
```

Root `README.md` is the overview; `docs/README.md` lists every document. Tests
live beside their modules inside each directory.

## 2. Module map

### Core state (backend-neutral, pure)

| File | Owns | Notes |
|---|---|---|
| `core/types.blood` | `Point`, `Size`, `Rect`, `Insets`, tag bitmask helpers, `Direction`, `SnapPosition`, modifier masks, keysyms, `SizeHints`, `Rgba` | no model/runtime deps; tag bit 20 is scratchpad |
| `core/geom.blood` | shared numeric helpers (saturating add, min/max/clamp/abs/round/ceil, FNV hash step) | shared by all modules |
| `core/model.blood` | `Client`, `Monitor`, `Model`, `ClientMode`/`Presentation`, scratchpad snapshots, `Effect` enum, `vec_without` | each `Monitor` owns its clients; `Effect` is the runtime->backend output vocabulary |
| `core/core_state.blood` | `CoreState` (model + config + mode + focus memory + pending hides/tmp rules + status) | modes: Default/Overview/PlacementSession/Named |
| `core/keyboard.blood` | binding scope selection, key resolution, numlock cleanup, mode reset, passive bindings | `handle_keysym` is called by runtime |
| `core/keyboard_layout.blood` | XKB layout list state and `setxkbmap` argv | shells out like the Rust original |
| `core/startup.blood` | CLI parsing, backend auto-detect, help/config template, `BackendColors`, config path | pure; used by `main.blood` |

### Layout

| File | Owns | Notes |
|---|---|---|
| `layout/layout.blood` | weighted split tree (`Node`/`LayoutTree`), presets, insert/reconcile, resize/swap/promote, `FRect` float math | `Axis.Vertical` = vertical split line, children left->right |
| `layout/layout_manager.blood` | `LayoutCommand` (Tile/Grid/Floating/Maximized/BottomStack), lens vs slot semantics, master count, key move/resize | presentation lives in arrange |
| `layout/insertion_targets.blood` | public insertion planner API: `insertion_targets`, `plan_insertion`, `apply_insertion`, nearest/directional hit testing, `layout_fingerprint` | pure; memo key de-dupes topologies; see module header |
| `layout/insertion_tree.blood` | insertion target types and pure tree geometry: node keys, bounds/constraints, path/leaf/child-range helpers | pure |
| `layout/insertion_edges.blood` | edge-scope enumeration and tree rewrites: scope/child-range/aligned inserts, candidate builders, swaps | pure |
| `layout/arrange.blood` | border widths, gaps, slot hints, fullscreen/z-order projection, bar/title/focus-cycle order | mutates layout trees via reconcile |

### Window-manager logic

| File | Owns | Notes |
|---|---|---|
| `wm/actions.blood` | named action validation, overview policy + dispatcher `execute_named`/`execute_action` | action names are stable CLI/IPC identifiers |
| `wm/action_catalog.blood` | `action_catalog` (`ActionDoc` list), `parse_named_action*` and `format_action_list` | drives `--list-actions`, config parse, IPC RunAction |
| `wm/action_handlers.blood` | named-action helpers: focus/resize/move, tags/views, modes, bar, scratchpad, spawn, monitor transfer | shared by the dispatcher tables |
| `wm/placement_actions.blood` | keyboard tree placement session helpers (begin/select/preview/apply/cancel, swap/resize/cycle/center) | pure `CoreState` state machine |
| `wm/focus.blood` | focus resolve/commit, modal redirect, directional focus, `FocusFollowsMouseMode` (focus-follows-mouse) | `EdgePolicy`: Overflow/Wrap/None |
| `wm/tags.blood` | view ops, client tag assignment, shift/swap/sticky/distribute/rename | pure `Model` helpers |
| `wm/rules.blood` | rule matching/defaults/apply, monitor selectors, scratchpad identity, launch/pending tmp rules | rules apply at manage time |
| `wm/manage.blood` | `WindowProps` -> adopt client, unmanage, visibility projection, `layout_all` | monitor ownership invariant |
| `wm/floating.blood` | floating/snap/fullscreen/maximize transitions, scratchpad geometry/promote/hide/show/restore | edge scratchpad slide-out pending state |
| `wm/overview.blood` | overview card layout/order/navigation/projection | projects all tags of selected monitor |
| `wm/menus.blood` | instantMENU command/input models, window switcher, layout chooser, property editor, tray menu specs | external process spec builders |
| `wm/desktop.blood` | exec/autostart, monitor snapshots/hooks, wallpaper argv (`feh`/`swaybg` shape shared with `services/wallpaper.blood`), TOML persist edits, config reload | host process spawning delegated to runtime |
| `wm/hover.blood` | hover-offer state machine and pointer hover/focus policy helpers | split from mouse_runtime |
| `wm/drags.blood` | tiled move/resize drag state and insertion preview planning | uses `arrange_minimums` |
| `wm/title_drag.blood`, `wm/tag_drag.blood`, `wm/tree_resize.blood`, `wm/slop.blood`, `wm/overlay.blood` | title-bar drag/reorder, tag-drag, tree resize handles, slop selection, layout preview overlays | pure+state helpers |
| `wm/model_helpers.blood`, `wm/model_invariants.blood` | model lookup/update helpers and invariant diagnostics | shared by drags/focus/tests |
| `wm/warp.blood` | pointer warp policy (`clamp_into` with 10 px inset, monitor/client/snap/resize-corner targets) | Rust `mouse/warp.rs`; pure |
| `wm/gestures.blood` | sidebar volume swipe + bottom-bar swipe/click-hold gesture state machines/targets | pure policy + runtime updates |
| `wm/hot_corner.blood` | latched/hysteretic top-right hot corner (20x4 activate / 40x30 keep, startup-silent `Unseen` latch) toggling edge scratchpad | Rust `mouse/hot_corner.rs` + anti-thrash UX; pure + native runtime tests |
| `wm/touch.blood` | WM touch press claim/gesture routing (bar cells, borders, overview, sidebar/root, layer/popup/lock) | paired with `WaylandInputPolicy` and `backend/wayland/touch_host.blood` |

### Configuration

| File | Owns | Notes |
|---|---|---|
| `config/config.blood` | `EffectiveConfig` structs/defaults, theme palettes, `ConfigKind`/`ConfigSlot`/`ConfigKey` registry, config key lookup | registry drives `--print-config` and runtime config keys |
| `config/config_toml.blood` | TOML decode/validation, includes merge, keybind/action decode, colour tables | mirrors Rust schema; unknown keys rejected |
| `config/config_decode.blood` | keysym-from-name decode, compiled default keybinds, placement keybinds, keybind merge/find | uses `config/keysym_table.blood` |
| `config/keysym_table.blood` | complete libxkbcommon keysym name/value table plus generated lower-case lookup | `scripts/generate_keysym_lookup.py --check` |
| `config/config_template.blood` | full `--print-config` TOML template builder | driven by config registry |
| `config/config_runtime.blood` | runtime `section.field` get/set/toggle and list | used by IPC config commands and actions |
| `config_load.blood` | read config root + recursive includes, decode effective config | host Fs/Host effects |
| `logging.blood` | `INSTANTWM_LOG` level parsing/default warning, gating, stderr line format, `log_*` helpers | Rust `src/logging.rs`; pure helpers tested VM |
| `ui/status_source.blood` | status producer process, i3bar/plain frame ingestion, source precedence, click events | bounded reads; built-in clock fallback |

### Runtime and backend boundary

| File | Owns | Notes |
|---|---|---|
| `runtime/backend.blood` | `Backend` (including `apply_input_config` and `sync_portal_triggers` default no-ops) and `TextMetrics` effect services, `BackendEvent`, `BackendOutput`, cursor constants, `FakeBackend`/`FakeBackendLive`, `TextMetrics.Approx` | tests `provide { FakeBackendLive }` |
| `runtime/runtime.blood` | `Runtime` struct, `apply_effects_rt`, spawn/process wiring, startup/reload side effects, `portal_trigger_fingerprint`/`sync_portal_trigger_grabs` | loop split into files below |
| `runtime/events.blood` | `handle_event`/`handle_event_deferred`, event dispatch, post-event reconciliation | per-event handlers delegate to input/client_messages |
| `runtime/loop.blood` | poll loop, `MotionCoalescer`, per-tick housekeeping (`tick_*`) | `run_initial_setup`, tick ordering |
| `runtime/input.blood` | pointer/key button press/release and keyboard event handlers | uses pure hover/drag policies |
| `runtime/client_messages.blood` | property refresh, EWMH/ICCCM client messages and modal/fullscreen/max state | `refresh_properties_outcome` |
| `runtime/monitors.blood` | monitor config fingerprints, UI metrics, output reconciliation | `monitor_config_hash` tick path |
| `runtime/tray.blood` | tray sync/click/menu helpers | D-Bus/tray bridge |
| `runtime/menu_runtime.blood` | menu process tick and chooser interception | shared external instantmenu presenter |
| `runtime/cursor_apply.blood`, `runtime/fonts_apply.blood` | live cursor/font config hashes and backend apply ticks | config change fingerprints |
| `runtime/animation.blood` | `AnimationQueue` geometry + border-width transitions (`SurfaceAnchor`/framed-rect math, per-window placed/displayed border, timing/speed/disable/threshold policy, spawn/tag-slide/decorative-show/preview starts, per-frame `SetBorder`+`Configure`, animated visibility projection) | pure VM + native runtime sequences in `runtime/animation_tests.blood` |
| `runtime/input_apply.blood` | sorted-key `input_config_fingerprint` and `tick_input_config` (`Runtime.input_config_fp` diff → `Backend.apply_input_config` only on change) | live IPC Input/Config Set/reload input application (M12) |
| `runtime/mouse_runtime.blood` | compatibility index stub after W6 split | policy lives in `wm/hover.blood`, `wm/drags.blood`, `wm/title_drag.blood`, `wm/tag_drag.blood`, `wm/tree_resize.blood`, `wm/slop.blood`, `wm/overlay.blood`, `wm/model_helpers.blood`, `wm/model_invariants.blood`, `ui/bar_hit.blood` |
| `runtime/menu_process.blood` | external instantmenu process lifecycle (spawn/read/write/reap), shared single presenter session for WM choosers, tray menus and portal prompts (`start_portal`/`poll_portal`) | tested natively |
| `services/wallpaper.blood` | Wayland/DRM/nested wallpaper helper lifecycle: pure `WallpaperModel` (coalesce latest, replace/exit/timeout) + tick-driven `WallpaperProcess` owning one `swaybg -i <path> -m fill`; IPC spawn interception and runtime shutdown | pure VM + native fake-swaybg tests in `services/wallpaper_tests.blood` |
| `ipc/ipc.blood` | wire types (`IpcCommand`, `Response`, snapshots), JSON encode/decode, version check, read-only `handle_query` | JSON shape is a stable external contract |
| `ipc/ipc_server.blood` | IPC server object, bind/adopt/poll and tick loop | split from socket/query/command modules |
| `ipc/ipc_socket.blood` | Unix socket bind/adopt/stale-socket probing | `statx`/connect checks |
| `ipc/ipc_query.blood` | read-only query handler routing | `handle_query` |
| `ipc/ipc_command.blood` | mutating command routing, config/input/monitor persistence helpers | test commands |
| `ipc/ipc_persist.blood` | TOML persist edits and apply pipeline | atomic writes |
| `ipc/ctl.blood` | `instantwmctl` argv parse, socket request, response text/JSON formatting | CLI flags/action names stable |
| `ui/bar.blood` | model-free bar scene: snapshots, tag/window/title colouring, status block layout | pure, no CoreState |
| `ui/bar_paint.blood`, `ui/bar_hit.blood`, `ui/bar_status.blood`, `ui/bar_i3bar.blood` | paint-list build, hit testing, status blocks and i3bar parsing | split from bar.blood |
| `ui/bar_runtime.blood` | `CoreState` -> `BarInputs`/`MonitorBarSnapshot`, widths via `TextMetrics`, `paint_bars*`, tray slots/menu, title drag order | bridge to backend bar windows |
| `ui/paint.blood` | `PaintColor`, `TextRole`, `PaintItem` (Rect/Text/Blit), `PaintList`, baseline + RGBA nearest scaling | backend-neutral display list |
| `ui/menu_ui.blood` | native tray-menu row model, filter/selection/key routing | used when tray menu is rendered by WM |
| `backend/wayland/bar_list.blood` | fixed-capacity `Copy` bar window list | used in `std.cell.Cell` |

### Backends and system integration

| File | Owns | Notes |
|---|---|---|
| `backend/x11/x11.blood` | `XcbHost` extern service, `WmEvent`/wire structs, event-kind constants/names | mirrors `x11_host.h` |
| `backend/x11/x11_backend.blood` | `X11Backend(handle)` layer implementing `Backend`, `X11TextMetrics`, config + portal passive grabs (`portal_grab_plan`/`x11_reinstall_portal_grabs`), drags, XEmbed tray bridge | mutable state in `std.cell.Cell`; `@repr(C)` mirrors |
| `backend/x11/x11_constants.blood` | X11 event-mask/atom constants and the `X11Atoms` table | |
| `backend/x11/x11_state.blood` | small X11 state records: grabs, portal triggers, drag state, client bind table, owned/managed/pending-unmap windows | pure |
| `backend/x11/x11_decode.blood` | property decoding, event translation and paint/cursor conversion | pure |
| `backend/x11/x11_ewmh.blood` | EWMH/visibility helpers and host query helpers | |
| `backend/x11/x11_randr.blood` | RandR apply ordering, geometry, refresh and lid suppression | pure planning and native XCB calls |
| `backend/wayland/wayland.blood` | `WlHost` extern service, Wayland wire structs/events, pure protocol policy (xdg positioner, layer reserves, idle, cursor, selection MIME, activation, text input, popup, capture, scale, buffer draw mode) | mirrors `wayland_host.h`; `wl_*` exports are called by backends/DRM |
| `backend/wayland/wayland_backend.blood` | `WaylandBackend`/`WaylandTextMetrics` layers, `apply_wayland_effect`, `wayland_scroll_factor_x10000`/`wayland_apply_input_config`, bar creation | uses `WlHost`; shared border/effect helpers use `wayland_*`; live `[input.*]` scroll factor |
| `backend/wayland/wayland_scene.blood` | pure hit-test mirror of `backend/wayland/core_host.blood` plus shared visibility, bar-pick and band-order decisions (`WmwlSceneItem`, layer constants) | native tests cross-check the Blood host scene walk; production hit walk consumes Blood band tokens |
| `backend/wayland/wayland_input_policy.blood` | `WaylandInputPolicy`/`WlInputHost` service: deferred touch claim verdict + host touch bridge | Complete touch delivery host in `backend/wayland/touch_host.blood` |
| `backend/wayland/tablet_policy.blood` | libinput tablet/pad translation, integer reference helpers, bus-string mapping | pure helpers; live tablet devices in `backend/drm/drm_host_input.blood` |
| `backend/wayland/wayland_commit.blood` | toplevel lifecycle, FIFO and timer wait decisions, pure buffer model | `backend/wayland/wayland_lifecycle_tests.blood` and native snapshots |
| `backend/wayland/wayland_wire.blood`, `generated/wayland_events.blood` | Borrowed resource handles, shared release callback and generated event senders | Regenerate with `python3 scripts/generate_wayland_events.py` |
| `backend/wayland/gamma.blood`, `backend/wayland/transient_seat.blood`, `backend/wayland/security_context.blood` | Gamma ramp ownership/publication/restoration (host in `backend/wayland/gamma_host.blood`, output registry in `backend/wayland/output_registry.blood`), transient seat and security-context Blood FFI hosts | Protocol hosts, resource tables and metadata/listener state live in Blood FFI modules |
| `backend/drm/drm_lease.blood` | DRM lease request validation and grant/finish/revoke transitions; protocol host in `backend/drm/drm_lease_host.blood` | Kernel leases and hardware discovery in `backend/drm/drm_host_discovery.blood` |
| `backend/wayland/output_config.blood` | wlr-output-management head request validation/state, apply/test reconcile and broadcast gating; `[monitors]` apply normalization/scale rounding/transform clamp/change detection; output power mode policy; complete Blood FFI protocol host in `backend/wayland/output_host.blood` | Live resources/lists/wire sends in Blood FFI host; host sync/state broadcast via existing C exports; models in `backend/wayland/output_config_tests.blood`, native clients in `wayland_misc_tests.c` |
| `backend/wayland/toplevel_ext.blood` | Foreign-toplevel handle lifecycle and wlr state masks; complete ext/wlr protocol host in `backend/wayland/toplevel_ext_host.blood` | Resource lists/events managed in Blood FFI host; legacy host/surface fields via generated accessors |
| `backend/wayland/gestures.blood` | Complete wp_pointer_gestures_v1 Blood FFI host: inner objects/delivery, host gesture entry points, parent libwayland-client binding/forwarding | No C peer; live protocol resources/proxies/serials/wire args stay outside the finite model |
| `backend/wayland/activation.blood` | xdg-activation token resource single-commit state plus ring reservation wrap/counter and target-surface fallback; protocol host in `backend/wayland/extra_host.blood` | Token ring storage in legacy host fields via generated accessors; models in `backend/wayland/activation_tests.blood` and `backend/wayland/ext_compat_tests.blood` |
| `backend/wayland/toplevel_icon.blood` | xdg-toplevel-icon object, buffer and pending/applied lifecycle; complete Blood FFI protocol host in `backend/wayland/toplevel_icon_host.blood` | Resource pointers, pixel snapshots and destroy listeners managed in Blood FFI host |
| `backend/wayland/pointer_constraints.blood` | Constraint activation/detach lifecycle and region clamping; complete input-extension Blood FFI host (constraints, relative pointer, warp, shortcuts inhibit, virtual keyboard/pointer, axis hooks) in `backend/wayland/input_ext_host.blood` | Live pointer/surface checks and C event dispatch via existing exports/generated field accessors |
| `backend/wayland/workspace_protocol.blood` | ext-workspace queue/commit/sync and fallback state; complete Blood FFI protocol host in `backend/wayland/workspace_host.blood` | Native clients in `backend/wayland/workspace_protocol_native_tests.blood`; live resources/wire sends stay in Blood FFI host |
| `backend/wayland/region.blood` | wl_region coordinate clamp and rectangle subtraction pieces | Complete surface/compositor/region/subcompositor host in `backend/wayland/surface_host.blood`; growable region records allocated in Blood FFI host |
| `backend/wayland/image_capture.blood` | Image-capture session/frame/cursor validation and completion state; complete ext-image-copy-capture/source Blood FFI host in `backend/wayland/image_capture_host.blood` | Resources/frames/sessions owned in Blood FFI host; GL/dmabuf/capture pixel work via existing C renderer exports |
| `backend/wayland/desktop_ext.blood` | Viewport commit validation and commit-timing timestamp policy | Complete Blood FFI protocol host in `backend/wayland/desktop_ext_host.blood` |
| `backend/wayland/desktop_layers.blood` | Layer-shell pending/layer validation, session-lock ownership/surfaces/focus, idle inhibit/notify transitions, screencopy clamp/format/copy policy; complete Blood FFI protocol host in `backend/wayland/desktop_host.blood` | Live resources/lists/timers/GL capture via Blood FFI host and existing C exports |
| `backend/common/input_target.blood` | Effective keyboard focus target precedence | Complete input host in `backend/wayland/input_host.blood` (seat/keyboard/pointer/xkb/focus/cursor); legacy host fields via generated accessors |
| `backend/common/window_policy.blood` | Wayland window props flags and map/unmap/presentation visibility transitions; complete flat window API Blood FFI host in `backend/common/window_host.blood` | Legacy host/surface fields via generated accessors; C resource/layout helpers called through FFI |
| `backend/wayland/text_input.blood` | Text-input pending/latched state, input-method handshake and popup placement; complete Blood FFI protocol host in `backend/wayland/text_input_host.blood` | Resources, string bytes, keymap fds and pixels managed in Blood FFI host; native clients in `wayland_text_input_tests.c` |
| `backend/wayland/data_device.blood` | Data-device/primary-selection/drag-and-drop policy: owner/broadcast delivery, clipboard read/write, offer lifecycle, drag focus/drop, data-control binding and source cleanup; complete Blood FFI protocol host in `backend/wayland/data_host.blood` | Resources/MIME records/offers managed in Blood FFI host; fd transfer/bytes via direct FFI/existing C hooks |
| `backend/wayland/fractional_scale.blood` | Pre-120ths fractional scale quantization | Complete host in `backend/wayland/extra_host.blood`; output scale storage via generated host-field accessors |
| `backend/wayland/xdg_shell.blood` | xdg-shell role/geometry/configure/positioner/popup policy transitions; complete xdg-shell Blood FFI host in `backend/wayland/xdg_host.blood` | Models in `backend/wayland/xdg_shell_tests.blood`, native tests in `backend/wayland/xdg_shell_protocol_tests.blood` |
| `backend/wayland/desktop_ext_lifecycle.blood` | xdg-toplevel-drag handshake, xdg-foreign export/import lifecycle, alpha/content/fifo/commit-timing surface transitions, tearing hint and presentation feedback policy; complete Blood FFI protocol host in `backend/wayland/desktop_ext_host.blood` | Live resources/lists/strings, timers/buffers/GL and wire sends managed in Blood FFI host/C renderer |
| `backend/wayland/surface_lifecycle.blood` | Surface role validation, pending/attach-hold/subsurface/layer/popup/teardown policy transitions and plans | Complete wl_surface/compositor/region/subcompositor/subsurface Blood FFI hosts in `backend/wayland/surface_host.blood` + `surface_*.blood`; legacy host fields/mirrors via generated accessors; native clients in `wayland_surface_tests.c` |
| `backend/x11/xwayland_xwm.blood` | XWayland XWM policy state/transitions: serial association, window lifecycle/WM_STATE, configure policy, property/focus/`_NET_WM_STATE` decode, clipboard bridge flags, displayfd/reservation helpers; complete XWayland Blood FFI hosts in `backend/x11/xwayland_host.blood` + `xwayland_*.blood` | Live xcb/wl handles, bytes, sockets and processes managed in Blood FFI host; `wayland_xwayland_tests.c` holds native clients |
| `backend/wayland/dmabuf_policy.blood` | linux-dmabuf params/feedback, wl_drm probe/prime validation and linux-drm-syncobj surface transitions; complete DMA-BUF/wl_drm/syncobj Blood FFI host in `backend/wayland/dmabuf_host.blood` | Models in `backend/wayland/dmabuf_policy_tests.blood`, native tests in `backend/wayland/dmabuf_policy_protocol_tests.blood` / `wayland_dmabuf_tests.c`; GL/EGL/libdrm calls via direct FFI |
| `backend/common/dbus_policy.blood` | D-Bus host message gate/queue admission, bounded copy/drain/type/path/reply policy and client portal pending request/response classification; complete libdbus FFI host in `backend/common/dbus_host.blood` | `services/dbus_runtime.blood` keeps portal pending state; models in `backend/common/dbus_policy_tests.blood` |
| `backend/wayland/tablet_state.blood` | tablet-v2 object lifecycle and seat binding, descriptors/capabilities, proximity/focus, cursor gating, pad source/axis state and version gates; complete tablet-v2 Blood FFI hosts in `backend/wayland/tablet_host.blood` + `tablet_host_*.blood` | Live resources/lists/coordinates and parent proxy forwarding managed in Blood FFI host; generated table alloc/free helpers in `generated/tablet_host_fields_generated.blood`; native clients in `wayland_tablet_tests.c` |
| `backend/wayland/render_policy.blood` | Output transform/scale and mirror projection math, surface content size/UV crop, shm sampling/draw-mode policy, frame pacing/present bookkeeping, capture layout and alpha/visibility ordering | Complete Blood hosts in `backend/wayland/render_host.blood` and `backend/wayland/core_host.blood`; models in `backend/wayland/render_policy_tests.blood`, native hooks in `wayland_render_tests.c` |
| `backend/wayland/bar_policy.blood` | Bar slot reuse/removal, draw sizing/mapping transitions, fill/image/glyph clipping and alpha plans, face selection order, bounded fallback cache and font metrics | Complete bar overlay host in `backend/wayland/bar_host.blood` with direct FreeType/Fontconfig FFI; models in `backend/wayland/bar_policy_tests.blood`, native clients in `wayland_misc_tests.c` |
| `backend/wayland/ext_compat.blood` | Compatibility protocol version clamp, decoration/cursor-shape/fractional-scale policy; complete Blood FFI protocol host in `backend/wayland/extra_host.blood` | Live resources/globals/wire sends managed in Blood FFI host; models in `backend/wayland/ext_compat_tests.blood`, native clients in `wayland_misc_tests.c`/`wayland_extra_tests.c` |
| `backend/x11/x11_host_policy.blood` | X11 host policy/state hooks (`@c_fn`) for property filtering, configure/visibility clamping, mask suppression, input selection, draw/font fallback, RandR output/lid cache and XEmbed tray bridge | Complete Blood FFI hosts in `backend/x11/x11_core_host.blood`, `backend/x11/x11_window_host.blood`, `backend/x11/x11_input_host.blood`, `backend/x11/x11_draw_host.blood`, `backend/x11/x11_randr_host.blood`, `backend/x11/x11_tray_host.blood`; tests in `backend/x11/x11_host_policy_tests.blood`, native clients in `x11_host_tests.c` |
| `backend/drm/drm_host_policy.blood` | DRM host runtime (session/hotplug events, held keys/VT switch, pad gating, input generation), output enable/modeset/render/submit/commit-plan/reprobe, projection bounds, connector selection/order, seat/driver/displaylink and tablet-bus mapping | Complete DRM/KMS/GBM/EGL/libinput/seat Blood FFI hosts in `backend/drm/drm_host_impl.blood` + `drm_host_*.blood`; models/tests in `backend/drm/drm_host_policy_tests.blood` |
| `backend/wayland/extension_host_policy.blood` | Shared extension host policy: protocol bind versions and sandbox capability filter, ext-workspace custom-name/text policy, toplevel-icon sizes and applied-buffer selection, image-capture target/cursor/dmabuf policy, security-context listener/client lifecycle and fd validation, DRM-lease device/connector/uid/test-offer policy | Workspace, security, gamma, DRM-lease, foreign-toplevel, toplevel-icon, output and image-capture hosts moved to Blood FFI; models in `backend/wayland/extension_host_policy_tests.blood`; live resources/lists/timers/fds/buffers/GL/kernel DRM leases stay in Blood FFI/C |
| `backend/wayland/input_host_policy.blood` | Seat/dispatch capabilities, WM-claimed border buttons, layer keyboard reconcile/user policy, cursor sizing/presentation/set plans, pointer axis batch/delivery plans, constraint activation/region latch, relative/warp/inhibit/virtual input, key routing/repeat/modifier helpers | Complete input host in `backend/wayland/input_host.blood` and extension host in `backend/wayland/input_ext_host.blood`; models in `backend/wayland/input_host_policy_tests.blood`, native clients in `wayland_input_host_tests.c` |
| `backend/wayland/hostwin_policy.blood` | Parent host window policy: output membership/scale, host configure/close, window protocol lookup, seat capability plan, key/shortcut/pointer routing and cursor config/cache/export eligibility | Complete parent host-window Blood FFI hosts in `backend/wayland/hostwin_host.blood` + `hostwin_*.blood`; models in `backend/wayland/hostwin_policy_tests.blood`, native regressions in `wayland_hostwin_tests.c` |
| `backend/wayland/desktop_host_policy.blood` | Remaining desktop host policy/state: layer-shell request/configure/ack/placement, lock surface ack serial, idle inhibitor/timer policy, screencopy request/copy plans, foreign-toplevel announce/props/state/output policy, transient-seat capability/cookie policy | Complete Blood FFI protocol hosts in `backend/wayland/desktop_host.blood`, `backend/wayland/toplevel_ext_host.blood`, `backend/wayland/transient_seat.blood` and layer configure hooks in `backend/wayland/surface_host.blood`/`backend/wayland/surface_commit.blood`; native clients in `wayland_desktop_host_tests.c` |
| `backend/wayland/wayland_core_policy.blood` | Event ring reserve/grow/drop/coalescing, activation token ring mint/prune/consume/launch metadata, output scale/transform/bind accessors and flush/pump gating | Complete Blood core host in `backend/wayland/core_host.blood`; native regressions in test-only `wayland_core_tests.c`; models in `backend/wayland/wayland_core_policy_tests.blood` |
| `backend/wayland/touch_delivery.blood` | wl_touch contact slot/focus state, native vs pointer-emulation selection, WM pending ring/verdict/consume/capture transitions, pseudo release codes, cancellation and shape/orientation version checks; complete Blood FFI delivery host in `backend/wayland/touch_host.blood` | State mirrored in `wayland_host.h`; native clients in `wayland_touch_tests.c` |
| `backend/wayland/raster_text.blood` | Shared UTF-8 decode, icon role and bounded font miss cache | Called by both rasterizers |
| `backend/common/selection.blood` | X11<->Wayland clipboard ownership and Wayland selection/DnD policy + packed C hook codes | Complete Wayland data-device host in `backend/wayland/data_host.blood` and XWayland clipboard host in `backend/x11/xwayland_clipboard.blood` |
| `backend/common/monitor_policy.blood` | `[monitors]` patch resolution, mode matching, mirror fit ladder, output layout/compaction | pure data decisions |
| `backend/x11/xwayland.blood` | display parsing/paths, window classification, ICCCM WM_STATE, `_NET_WM_STATE` decode, `XwlHost` service | Complete XWayland host in `backend/x11/xwayland_host.blood` + `xwayland_*.blood` |
| `backend/x11/systray.blood` | XEmbed tray model/layout, atoms, C bridge (`@c_fn` callbacks + `XEmbedTrayCState`) | Complete XEmbed tray host in `backend/x11/x11_tray_host.blood` |
| `backend/drm/wayland_drm.blood` | DRM monitor-config policy (`drm_apply_monitor_config`) | Complete host in the `drm_host_*.blood` split; hardware TODO(hw) |
| `backend/drm/drm_layout.blood` | Connector/CRTC assignment, layout/pointer hit regions, connector/name tables, multi-head name formatting | pure |
| `backend/drm/drm_policy.blood` | DRM seat name, mode/plane selection, VT session state machine, lid policy | pure |
| `backend/drm/drm_input.blood` | libinput config mapping, touch mapping/payload builders, plus touch snapshot staging/parsing/command state and host mapping hook | Host mapping in `backend/drm/drm_host_input.blood`/`backend/drm/drm_host_session.blood`; live libinput devices and hardware coordinates stay at the FFI boundary |
| `backend/drm/drm_host.blood` | DRM host wire records, C policy hooks and host-facing helpers | mirrors `backend/drm/drm_host_impl.blood` and its split siblings |
| `services/dbus.blood` | flat Blood wrapper over `backend/common/dbus_host.blood` (`DbusHost` extern service, message/iterator helpers) | handles are opaque u64 |
| `services/dbus_runtime.blood` | tray/portal/backend connections, polling, SNI fetch/discovery, portal apply/rebind, pending action queue | bounded per tick |
| `services/sni.blood` | `StatusNotifierItem` model, icon resolution, layout cells, DBusMenu decode, item calls | libdbus host via `DbusHost`/`backend/common/dbus_host.blood` |
| `services/portal.blood` | GlobalShortcuts client state machine, shortcut ids/chords/actions, trigger parse/text/validation, reserved-chord config | |
| `services/portal_backend.blood` | `org.freedesktop.impl.portal.desktop.instantwm` service: CreateSession/BindShortcuts/ListShortcuts/ConfigureShortcuts, Session/Request objects, ShortcutsChanged/Activated/Deactivated, key press/release matching, `portal_backend_triggers` for backend grabs/key hooks, config reserved sync | needs `DbusHost`; startup via `DbusRuntime.connect`/`portal_backend_start`; triggers synced by runtime `sync_portal_trigger_grabs` |
| `services/portal_store.blood` | Rust-compatible `global-shortcuts.toml` store (XDG state path, 0600 atomic durable write, generation ordering) | pure encode/decode + `std.sys.Fs` save |
| `services/portal_prompt.blood` | Pure shortcut approval prompt state machine (edit/allow/cancel/conflicts) | no host effects |
| `services/portal_prompt_runtime.blood` | Rust `src/shortcuts/ui.rs` prompt builders (clean, approval/conflict/error markup, editor argv/options) and runtime driver `portal_prompt_tick` over `Runtime.menu_process` | Shared menu session after `tick_dbus`. Deny and notify on presentation failure. |
| `systray/icon_theme.blood` | freedesktop icon theme index/search/cache/decode | pure helpers + Fs |
| `ui/menu_ui.blood` | native tray menu model/key handling | |

### Host modules and shared ABI

No handwritten production host C remains. Blood owns protocol state, dispatch,
lifetimes and backend execution through direct FFI; `x11_host.h` /
`wayland_host.h` remain the shared C ABI contracts (wire/host record layouts +
prototypes for independent native test clients and generated field accessors),
while implementations are split by Blood FFI host module:

| Blood FFI hosts | Role |
|---|---|
| `backend/wayland/core_host.blood` | display/socket setup, host_pump_events/host_flush, event/activation rings, output bind, scene snapshot and hit test |
| `backend/wayland/hostwin_host.blood` + `backend/wayland/hostwin_proxy.blood`, `backend/wayland/hostwin_xcursor.blood`, `backend/wayland/hostwin_cursor.blood`, `backend/wayland/hostwin_output.blood`, `backend/wayland/hostwin_input.blood`, `backend/wayland/hostwin_session.blood` | parent connection, proxy/xcursor/cursor export, host window/seat listeners, output membership and live nested scale; `backend/wayland/hostwin_test_hooks.blood` is test-batch only |
| `backend/drm/drm_host_impl.blood` + `backend/drm/drm_host_state.blood`, `backend/drm/drm_host_session.blood`, `backend/drm/drm_host_discovery.blood`, `backend/drm/drm_host_scanout.blood`, `backend/drm/drm_host_tablet.blood`, `backend/drm/drm_host_input.blood`, `backend/drm/drm_host_egl.blood`, `backend/drm/drm_host_api.blood` | DRM/KMS/GBM/EGL/libinput/seat session (ABI/state/session/discovery/scanout/tablet/input/EGL/public API); `backend/drm/drm_host_test_hooks.blood` is test-batch only |
| `backend/x11/x11_core_host.blood` | X11 connection lifecycle, error counter, atom cache, event pump, session env |
| `backend/x11/x11_window_host.blood` | X11 configure/map/focus/raise/kill, properties, messages, bar/overlay windows |
| `backend/x11/x11_input_host.blood` | X11 keymap/modmap, grabs, XInput2, cursor shapes |
| `backend/x11/x11_draw_host.blood` | Xft fonts, text decode/measure/draw, rect/image drawing, release |
| `backend/x11/x11_randr_host.blood` | RandR output/mode queries, individual screen resize and CRTC requests |
| `backend/x11/x11_tray_host.blood` | XEmbed manager window/selection, live tray bridge |
| `backend/wayland/render_host.blood` | wl_shm buffers, GLES2 scene renderer, shared frame_presented, capture FBO |
| `backend/x11/xwayland_host.blood` + `backend/x11/xwayland_xcb.blood`, `backend/x11/xwayland_window.blood`, `backend/x11/xwayland_clipboard.blood`, `backend/x11/xwayland_process.blood`, `backend/x11/xwayland_session.blood`, `backend/x11/xwayland_api.blood` | XWayland state/xcb helpers, windows/XWM, clipboard bridge, display reservation, session setup and public API |
| `backend/wayland/surface_host.blood` + `backend/wayland/surface_geometry.blood`, `backend/wayland/surface_sync_cache.blood`, `backend/wayland/surface_commit.blood`, `backend/wayland/surface_requests.blood`, `backend/wayland/surface_api.blood` | wl_surface/compositor/region, subcompositor/subsurfaces, frame callbacks, double-buffered state and public API |
| `backend/wayland/bar_host.blood` | bar overlay fonts/fallback cache/text/fill/image drawing |
| `backend/wayland/xdg_host.blood` | xdg-shell wm_base/surface/toplevel/popup/positioner |
| `backend/wayland/input_host.blood` | seat/keyboard/pointer/xkb/focus/cursor routing, deferred key policy, layer focus |
| `backend/wayland/input_ext_host.blood` | relative pointer, pointer constraints/warp, keyboard-shortcuts inhibit, virtual keyboard/pointer, axis hooks |
| `backend/wayland/touch_host.blood` | wl_touch delivery, pointer emulation, WM pending/claim/verdict state |
| `backend/wayland/tablet_host.blood` + `backend/wayland/tablet_host_announce.blood`, `backend/wayland/tablet_host_tools.blood`, `backend/wayland/tablet_host_pad.blood`, `backend/wayland/tablet_host_resources.blood`, `backend/wayland/tablet_host_parent.blood`, `backend/wayland/tablet_host_session.blood` | tablet-v2 manager/seat/tool/pad/group/ring/strip/dial host and parent proxy forwarding |
| `backend/wayland/data_host.blood` | data device manager, primary selection, drag-and-drop, data-control |
| `backend/wayland/desktop_host.blood` | layer-shell, idle inhibit/notify, session lock, screencopy |
| `backend/wayland/desktop_ext_host.blood` | presentation, viewporter, single-pixel, alpha, content-type, fifo, commit-timing, tearing, xdg-output/dialog/foreign/toplevel-drag |
| `backend/wayland/image_capture_host.blood` | ext-image-copy-capture/source sessions, frames, cursors |
| `backend/wayland/output_host.blood`, `backend/wayland/output_registry.blood`, `backend/wayland/gamma_host.blood` | wlr-output-management/power, output registry, gamma ramps |
| `backend/wayland/workspace_host.blood`, `backend/drm/drm_lease_host.blood`, `backend/wayland/toplevel_ext_host.blood`, `backend/wayland/toplevel_icon_host.blood` | ext-workspace, DRM leases, foreign toplevels, toplevel icons |
| `backend/wayland/extra_host.blood`, `backend/wayland/text_input_host.blood`, `backend/common/window_host.blood` | xdg-decoration/activation/cursor-shape/fractional-scale, text-input-v3/input-method, flat window ABI |
| `backend/wayland/dmabuf_host.blood` | EGL device/import probing, linux-dmabuf feedback, wl_drm, linux-drm-syncobj |
| `backend/common/dbus_host.blood`, `backend/wayland/transient_seat.blood`, `backend/wayland/security_context.blood`, `backend/wayland/gestures.blood` | libdbus connection/message/iterator, transient seats, security-context, pointer gestures |
| `backend/common/host_abi.blood`, `backend/x11/x11_host_abi.blood`, `backend/x11/xcb_host_abi.blood`, `backend/common/ffi_util.blood` | shared scalar boxes/integer helpers, canonical WmHost/libxcb ABI mirrors and shared wl_list/C-string/decimal FFI helpers |
| `protocols/wayland_protocols.c/.h` | embedded generated protocol tables (treat as read-only) |
| `*-protocol.c/.h`, `protocols/xdg-shell.xml`, etc. | generated/vendored protocol bindings (treat as read-only) |
| `generated/wmwl_fields_generated.c`, `generated/wmwl_state_generated.c`, `generated/wayland_host_fields_generated.blood`, `generated/surface_host_fields_generated.blood`, `generated/tablet_host_fields_generated.blood` | generated C/Blood ABI accessors/offsets, surface pending/cache mirrors, tablet table alloc/free lists and process state slots; regenerate with scripts (`scripts/generate_host_fields.py`) |

`@c_fn("wmwl_...")` / `@c_symbol("...")` names and `wm_*`/`wmwl_*`/`wmdbus_*`
functions are the C ABI; keep Blood declarations and C definitions in sync.

## 3. Core data flow

```
Blood host event pump (`backend/x11/x11_core_host.blood` / `backend/wayland/core_host.blood`)
  -> extern service XcbHost / WlHost (backend/x11/x11.blood / backend/wayland/wayland.blood)
  -> backend layer (X11Backend / WaylandBackend(.Nested|.Drm))
       translates wire events into BackendEvent
  -> Runtime.handle_event (runtime/events.blood)
       mutates CoreState via pure wm/* + layout/* functions
       returns Vec<Effect>
  -> apply_effects_rt (runtime/runtime.blood)
       Effect::Spawn/ShellSpawn -> std.sys.Process
       other Effect -> Backend.apply(effect)
  -> backend layer -> host ABI op (wm_* / wmwl_*)
```

Secondary paths:

- **Bars:** `Runtime` -> `paint_bars*` (`ui/bar_runtime.blood`) -> `BarInputs`
  -> `build_bar_snapshot` -> `paint_snapshot` (`ui/bar_paint.blood`) -> `PaintList`
  -> `Backend.paint_bar` -> C draw (Xft or Wayland bar overlay).
- **Keyboard:** C key event -> `BackendEvent.KeyPress` -> `handle_event` ->
  `handle_keysym` (`core/keyboard.blood`) -> `KeyAction` -> `wm/actions.blood`
  -> `Effect`s. On Wayland, `key_policy` withholds consumed keys from clients.
- **IPC:** `instantwmctl` -> JSON over Unix socket -> `IpcServer` poll in
  runtime loop -> `route_command` (`ipc/ipc_command.blood`) -> `IpcSnapshot`
  (`ipc/ipc.blood`) / actions / config persist -> JSON `Response`.
- **Status:** `ui/status_source.blood` child process (or clock) -> frames ->
  `CoreState.ipc_status_text` -> bar status snapshot/paint; clicks go back via
  stdin (`click_event_line`).
- **Tray:** D-Bus watcher/item discovery (`services/dbus_runtime.blood`, `services/sni.blood`) ->
  `Runtime.tray_items` -> bar slots; clicks -> SNI calls / DBusMenu menu
  (`ui/menu_ui.blood` or external instantmenu via `wm/menus.blood`).
- **Portal shortcuts:** client session (`services/portal.blood`/`services/dbus_runtime.blood`) offers
  WM keybinds to xdg-desktop-portal; decoded activations queue in
  `DbusRuntime.pending_shortcut_actions` and `runtime/loop.blood` runs them via
  `apply_effects_rt` (launch metadata + `intercept_menu_spawns`, so
  layout/window/property choosers and draw requests open instantMENU/slop).
  The embedded backend (`services/portal_backend.blood`) serves
  `org.freedesktop.impl.portal.desktop.instantwm` on its own connection,
  persists approvals in `services/portal_store.blood`, and emits
  Activated/Deactivated when `portal_backend_press`/`release` match a granted
  trigger. `portal_backend_triggers` is fingerprinted by runtime
  `sync_portal_trigger_grabs` (tick, reload/config reserved sync, startup,
  shutdown) and pushed to `Backend.sync_portal_triggers`: X11 installs separate
  passive grabs (`portal_grab_plan`/`x11_reinstall_portal_grabs`, refreshed on
  MappingNotify/reload); Wayland/DRM rely on deferred key policy in
  `event_key_press`. Pending BindShortcuts/ConfigureShortcuts prompts are
  presented through the shared instantMENU `Runtime.menu_process` session by
  `services/portal_prompt_runtime.blood`/`portal_prompt_tick` (approval list, per-shortcut
  `--input-only --initial-text` editor, conflict/error menus; Allow commits,
  Cancel/Request.Close dismisses). If there is no display, the presenter
  cannot start or it closes without a response, the request fails without
  changing grants. The runtime launches `notify-send` after replying.
- **Config reload:** IPC/runtime -> `reload_config` (`wm/desktop.blood`) ->
  `apply_config_to_state` -> `apply_reload_side_effects` (runtime) re-grabs
  bindings, repaints bars, reloads theme/layout/status.

## 4. Effects, services and conventions

- **Effect service** (`pub service Backend` / `TextMetrics` in
  `runtime/backend.blood`): swapped in tests with `provide { FakeBackendLive }`
  or `TextMetrics.Approx`; production provides `X11Backend`, `WaylandBackend`
  (`.Nested` / `.Drm` mode) and matching text metrics layers.
- **Extern services** wrap C shims: `XcbHost` (`backend/x11/x11.blood`),
  `WlHost` (`backend/wayland/wayland.blood`), `XwlHost` (`backend/x11/xwayland.blood`),
  `DrmHost` (`backend/drm/wayland_drm.blood`), `DbusHost` (`services/dbus.blood`). Host effects are
  refused by the VM engine; they need the native engine.
- **`std.cell.Cell`**: backend state that must mutate from inside an effect
  service op is held in cells (see `backend/x11/x11_backend.blood`,
  `backend/wayland/wayland_backend.blood`, `backend/drm/wayland_drm.blood`). `backend/wayland/bar_list.blood`
  documents why backend records stay `Copy`.
- **C hook convention:** pure Blood policy mirrors that C calls back into use a
  `*_ref`/`*_fallback` reference implementation and an `*_apply`/`*_decide`
  wrapper that consults the installed hook when present, falling back to the
  reference before hooks are installed. Native tests compare both sides.
- **Linear handles:** `Runtime`, `StatusSource`, `IpcServer`, `IpcPending`,
  D-Bus handles and `std.os.Fd` are linear; close/consume them on every path
  (`Runtime.close`, `StatusSource.close`, `IpcServer.close`).
- **Compatibility.** Preserve IPC JSON fields and commands, TOML keys,
  CLI flags and actions, serialized enum strings, X11 atoms and Wayland
  interfaces during refactors. Regenerate protocol bindings from their
  definitions. Keep C symbols and Blood `@c_symbol` declarations in sync,
  including `wm_*`, `wmwl_*`, `wmdbus_*`, `host_*` and `wm_test_*`.
  Match `@repr(C)` fields and order to the corresponding host headers.
- **Module boundaries.** Keep shared policy in Blood and native handles
  and protocol state across the Blood hosts. A short module header can explain
  ownership and dependencies. Name unfamiliar flags and bitmasks or
  explain them where they are used.
- **Naming:** full words in new code; `*_fixture_*` test helpers; shared
  fixtures in `test_fixtures_tests.blood` are `fixture_*`/`FIXTURE_*` (only
  `FX_RECT_800`/`fx_state_default` remain legacy names while reserved
  `backend/wayland/wayland_tests.blood` still calls them). No new
  `fx_*`/`rtt_*`/`brt_*` prefixes. `wl_*` in `backend/wayland/wayland.blood` is the
  Wayland host-policy namespace (still queued for a clearer split in
  `docs/audits/READABILITY-AUDIT.md`).

## 5. Tests, fuzz, benchmarks

- **Test discovery:** any `*_tests.blood` file joins the test batch; test-only
  `@c_fn` adapters live in `instantwm/**/*_test_hooks.blood` and join the
  `.Test` `test_hooks` batch so production builds skip them. Shared fixtures
  live in `instantwm/test_fixtures_tests.blood` (suffix puts it in the tests
  batch only; production builds skip it). It has no `test` blocks itself.
- **Native clients:** independent C clients live in the workspace
  `testclients/` package (a `test_deps` entry for `instantwm`), with Blood
  `provides` wrapped in `testclients/clients.blood`. Production builds do not
  compile `*_tests.c`.
- **Test selection and models.** [Testing](TESTING.md) covers the isolated
  runner, engine tags, and the scope and limits of each verification model.
- **Native host tests:** `backend/x11/x11_backend_tests.blood`,
  `backend/wayland/wayland_tests.blood`, `backend/x11/xwayland_tests.blood`,
  `backend/wayland/protocol_tests.blood`, `backend/drm/wayland_drm_tests.blood`, `services/sni_tests.blood`,
  `services/dbus_runtime_tests.blood`, `services/portal_backend_tests.blood`, `runtime/input_apply_tests.blood`, `runtime/menu_process_tests.blood`,
  `bench/*_roundtrip_tests.blood`, etc. They create real X/headless Wayland
  clients or compare host snapshots with the pure Blood models.
- **Fuzz/stress:** `fuzz/*_tests.blood` (VM tape/search based).
- **Benchmarks:** `bench/README.md`; run `blood bench bench/layout_bench.blood`
  etc; full harness `scripts/bench-runtime.sh` updates `docs/notes/RUNTIME-PERF.md`.
- **Screenshot/QA harness:** `scripts/README.md` (`capture_scenarios.sh`,
  `analyze_screenshots.py`, `capture_cursor_shapes.sh`).

## 6. How to change X

### Add or change a named action

1. Add the string + args/description in `wm/actions.blood` (`action_catalog`,
   `action_overview_policy` if needed).
2. Implement handling in `wm/action_handlers.blood` / `wm/actions.blood`
   (`execute_named`) or a relevant `wm/*` module returning `Vec<Effect>`.
3. Add/adjust tests in `wm/actions_tests.blood` (and `config/config_tests.blood`
   if default keybinds reference it). Action names are external identifiers:
   don't rename existing ones.

### Add a config key

1. Add the field + default to the relevant struct in `config/config.blood` and
   register it in `config_keys()` (section, field, `ConfigKind`/`ConfigSlot`).
   This feeds `--print-config` (`config/config_template.blood`) and runtime config keys.
2. Decode/validate it in `config/config_toml.blood` (and template tests if
   needed).
3. Implement runtime get/set/toggle in `config/config_runtime.blood`; if a
   reload is required, handle it in `wm/desktop.blood` (`apply_config_to_state`)
   and `runtime/runtime.blood` (`apply_reload_side_effects`).
4. Add tests in `config/config_tests.blood` / `wm/desktop_tests.blood`.

### Add an IPC command or query

1. Add the enum variant and wire shape in `ipc/ipc.blood`; implement read-only
   queries in `handle_query` with an `IpcSnapshot` field if needed.
2. Route mutating commands in `ipc/ipc_command.blood` (`route_command`), using
   `wm/actions.blood`/model helpers and returning `(Response, Vec<Effect>)`.
   Persisted edits go through `persist_*_edits` + `apply_persist_edits`.
3. Update `ipc/ctl.blood` argv parsing + text formatting if `instantwmctl`
   exposes it.
4. Add tests in `ipc/ipc_tests.blood`, `ipc/ipc_server_tests.blood`,
   `ipc/ctl_tests.blood`. Do not change existing JSON field/command names.

### Add a Backend effect

1. Add the variant to `Effect` in `core/model.blood` (or a `Backend` service
   method with a default in `runtime/backend.blood` if it is an op, not data).
2. Handle it in `runtime/runtime.blood` `apply_effects_rt` (and `dispatch_backend_effects`) if it needs process
   spawning/special routing; otherwise it goes to `Backend.apply`.
3. Implement in `backend/x11/x11_backend.blood`, `backend/wayland/wayland_backend.blood`,
   `backend/drm/wayland_drm.blood` (and `FakeBackendLive` in `runtime/backend.blood` for
   tests). Add the host op in the owning Blood host (`x11_*_host.blood` /
   `wayland_*_host.blood` or remaining host) and declare it in the extern
   service.
4. Add VM tests with `FakeBackendLive` and native tests where the wire/host
   behavior matters.

### Add or change a bar widget / paint item

1. Model/snapshot/colour changes: `ui/bar.blood`; paint list `ui/bar_paint.blood`,
   hit testing `ui/bar_hit.blood` (pure; no CoreState).
2. CoreState -> snapshot inputs, widths (`TextMetrics`), hover/tray wiring:
   `ui/bar_runtime.blood`.
3. New primitive: `ui/paint.blood` (`PaintItem`) + renderers in
   `backend/x11/x11_backend.blood`/`backend/wayland/wayland_backend.blood` and the Blood
   drawing hosts (`backend/x11/x11_draw_host.blood`, `backend/wayland/bar_host.blood`/`backend/wayland/render_host.blood`).
4. Tests: `ui/bar_tests.blood`, `ui/bar_runtime_tests.blood`,
   `ui/paint_tests.blood`, `ui/verify_paint_tests.blood`, native backend tests.

### Change layout or insertion behavior

1. Tree ops/presets/reconcile: `layout/layout.blood`.
2. Layout command semantics: `layout/layout_manager.blood`.
3. Drop targets/plans/hit testing: `layout/insertion_targets.blood` (planner
   and scoring), `layout/insertion_tree.blood` (types/tree geometry),
   `layout/insertion_edges.blood` (scope enumeration and rewrites); keep the
   memo/topology de-duplication invariants.
4. Borders/gaps/z-order/fullscreen placement: `layout/arrange.blood`.
5. Run `layout/layout_tests.blood`, `layout/insertion_targets_tests.blood`,
   `layout/verify_tests.blood`, `layout/verify_border_tests.blood`, and
   `bench/layout_bench.blood`.

### Add a host ABI operation

1. Declare in the extern service (`backend/x11/x11.blood` `XcbHost`,
   `backend/wayland/wayland.blood` `WlHost`, `backend/x11/xwayland.blood` `XwlHost`,
   `backend/drm/wayland_drm.blood` `DrmHost`, or `services/dbus.blood` `DbusHost`) with
   `@c_symbol("wm_..."/"wmwl_..."/"wmdbus_...")`; keep the `wm_*`/`wmwl_*`
   naming convention (ABI).
2. Add the prototype/comment to `x11_host.h` / `wayland_host.h` and implement
   in the owning Blood host (`backend/x11/x11_*_host.blood`,
   `backend/wayland/*_host.blood`, `backend/drm/*_host.blood`, `backend/common/*_host.blood`).
3. If a `@repr(C)` record crosses the boundary, update both sides and the
   `_Static_assert` layout checks in the header.
4. Add a native test (Xvfb for X11; headless Wayland host for Wayland) and a VM
   test for any pure translation in Blood.

### Add tests / fixtures

- Put unit tests beside the module as `<name>_tests.blood` with a short header
  comment. Use `test_fixtures_tests.blood` for shared fixtures; new fixture
  helpers should use descriptive names (e.g. `runtime_fixture_state`,
  `mouse_fixture_state`) and be `pub` only when shared across files.
- Use a focused regression test for behavior changes. For tests that need
  real host services, use `@tag("integration")` and provide them at the test
  boundary. Check the [test guide](TESTING.md) for native-only unit tests.
- Property/model tests use `pkg/verify` (`impl verify.Model<State, Act>`); see
  `runtime/hover_model_tests.blood` for the fixture/projection pattern.

## 7. Existing docs index

- [`../README.md`](../README.md) — overview, screenshots, build commands, benchmark.
- [`../STATUS.md`](../STATUS.md) — implemented/remaining feature matrix.
- [`README.md`](README.md) — documentation index.
- [`notes/TECH-DEBT.md`](notes/TECH-DEBT.md) — known debt, lint baseline, deferred items.
- [`audits/C-AUDIT.md`](audits/C-AUDIT.md) — C host audit details.
- [`architecture/PARITY.md`](architecture/PARITY.md), [`architecture/PROTOCOLS.md`](architecture/PROTOCOLS.md) — Rust parity and Wayland protocol coverage.
- [`BACKLOG.md`](BACKLOG.md), [`notes/ITERATION.md`](notes/ITERATION.md), [`notes/RUNTIME-PERF.md`](notes/RUNTIME-PERF.md), [`audits/QA-FINDINGS.md`](audits/QA-FINDINGS.md), [`audits/RUST-PARITY-AUDIT-2.md`](audits/RUST-PARITY-AUDIT-2.md).
- [`../scripts/README.md`](../scripts/README.md) — worktree flow + screenshot harness.
- [`../instantwm/bench/README.md`](../instantwm/bench/README.md) — benchmarks.
- [`audits/READABILITY-AUDIT.md`](audits/READABILITY-AUDIT.md) — readability audit, renames performed/deferred.
