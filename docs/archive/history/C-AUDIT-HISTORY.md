# C-host logic audit and extraction plan

Audit date: 2026-12-23. Tree: `/home/benjamin/stuff/instantWM-blood` (not a git
repo at the workspace root, so all counts are a snapshot; other agents were
editing during the read). Scope: the C hosts of the port plus the Blood policy
that already exists next to them.

Sources of truth used, and their staleness:

- `README.md`, `STATUS.md`, `docs/architecture/PARITY.md`, `instantwm/AGENTS.md` (conventions:
  `blood check` + `blood test` after edits, `blood guide` for the language).
- `docs/architecture/PARITY.md` counts are stale by construction (`wayland_host.c ~12,100` was
  written before the file was split; the split wayland `.c` files are now
  16,863 lines, and XWayland - listed as MISSING there - now exists as
  `wayland_xwayland.c`, 1,734 lines). `STATUS.md` still says "XWayland absent";
  the code disagrees. This audit follows the code, not the docs.
- All C in scope was read in full: `x11_*.c` (6 files), `x11_host.h`,
  `wayland_*.c` (20 files), `wayland_host.h`, `dbus_host.c`.
- The Blood counterparts were read where they hold the same policy:
  `backend/wayland/wayland.blood`, `backend/wayland/wayland_backend.blood`,
  `backend/x11/x11.blood`, `backend/x11/x11_backend.blood`, `backend/x11/xwayland.blood`,
  `backend/drm/wayland_drm.blood`, `services/dbus.blood`, `services/dbus_runtime.blood`,
  `runtime/backend.blood`, plus the test files named per item.

---

## 1. Summary

**Total C in scope: 21,385 lines** across 29 files (27 `.c` + 2 host headers).

| Classification | Lines | Share | Meaning here |
|---|---:|---:|---|
| PLUMBING | 19,157 | 89.6 % | Must stay C: libwayland resource lifetimes, `wl_list`, fds, GL/EGL, xcb requests/replies, libdbus iterators, DRM ioctls, Xft/FreeType text drawing, ABI structs, generated protocols, native test harness. |
| MOVABLE | ~2,228 | 10.4 % | Pure logic that has (or can have) a Blood home: state machines, policy decisions, geometry/format math, state tables, validation. |
| SUSPICIOUS | ~900 (overlap) | - | Logic that is bug-prone or duplicated between C and Blood (some also MOVABLE). |

Within MOVABLE, by what it takes to actually get the lines out of C:

| Extraction mode | Lines (est.) | Counts as |
|---|---:|---|
| DIRECT / REPORT-RAW - Blood already computes or can compute it before the C call | ~650 | real line removal now |
| CALLBACK - C asks a Blood function for the decision (precedent: `DbusHost.register_object` takes `std.ffi.CFn<fn(u64, u64) -> i32>`, services/dbus.blood:210-212) | ~1,200 | line removal after an ABI change |
| MIRROR - hot path (per motion/frame/commit), stays C, gets a Blood model + native cross-check | ~380 | safety, not line removal |

The single largest structural cluster is the **XWayland XWM**
(`wayland_xwayland.c`): roughly 700 lines of window-management policy that
duplicates `backend/x11/xwayland.blood`'s already-tested pure policy
(classification, launcher focus, WM_STATE, selection bridge, display parsing).

### Top 10 items (ranked by (bug risk + agent gain) / effort; see §6)

| # | Item | C location | Lines | Mode | Blood home | Proof |
|---:|---|---|---:|---|---|---|
| 1 | Layer-shell reserve edge/amount policy | `wayland_desktop.c:700-725` | 26 | REPORT-RAW | `backend/wayland/wayland.blood` | native `wayland layer reserves match the host` |
| 2 | XWM `_NET_WM_STATE` decode + action validation | `wayland_xwayland.c:468-487` | 20 | CALLBACK / mirror | `backend/x11/xwayland.blood` | native `xwayland net wm state decoding matches the runtime slots` |
| 3 | XWM launcher-focus policy | `wayland_xwayland.c:633-641` | 9 | CALLBACK | `backend/x11/xwayland.blood` | native `xwayland launcher focus matches override_redirect_takes_focus` |
| 4 | evdev button -> X11 detail mapping | `wayland_hostwin.c:290-305` | 16 | REPORT-RAW | `backend/wayland/wayland.blood` | native `wayland evdev button table matches the host` |
| 5 | NumLock modifier mask | `x11_input.c:100-115` | 16 | DIRECT | `backend/x11/x11_backend.blood` | native `x11 numlock mask matches the host table` |
| 6 | MIME offer matching (C vs Blood semantics diverge) | `wayland_data.c:68-78` | 11 | MIRROR | `backend/wayland/wayland.blood` | native `wayland mime offer matching agrees with mime_matches` |
| 7 | DRM best-mode selection | `wayland_drm.c:482-495` | 14 | REPORT-RAW | `backend/drm/wayland_drm.blood` | native `drm best mode agrees with drm_best_mode` |
| 8 | DRM output relayout | `wayland_drm.c:662-677` | 16 | REPORT-RAW | `backend/drm/wayland_drm.blood` | native `drm relayout agrees with drm_compact_layout` |
| 9 | `WM_DELETE_WINDOW` protocol check | `x11_window.c:83-106` | 16 | DIRECT | `backend/x11/x11_backend.blood` | native `x11 wm delete is sent only when advertised` |
| 10 | Session-lock focus selection | `wayland_desktop.c:355-366` | 12 | CALLBACK | `backend/wayland/wayland.blood` | native `wayland lock focus policy matches lock_keyboard_target` |

Just outside the top 10 but structurally the biggest: XWM managed-window
lifecycle (`wayland_xwayland.c:556-714`, score 2.5), the wl_surface commit
state machine (`wayland_surface.c:370-514`, 2.5), scene hit testing
(`wayland_core.c:106-154`, 2.67), and the X11/Wayland clipboard bridge
(`wayland_xwayland.c:716-918` + `wayland_data.c:246-335`, 2.25).

---

## 2. Method and definitions

**PLUMBING** - the line must stay in C because it *is* the platform: a
libwayland/libxcb/libdbus/libdrm object lifetime, an fd, a GL call, an Xft or
FreeType rasterization, a protocol marshaling table, an ABI struct, generated
code, or the native test harness. Marshaling a C struct into a flat Blood
record is plumbing even when it contains a few arithmetic lines.

**MOVABLE** - the line is a decision or a transformation over data that Blood
could own: state transitions, policy tables, geometry math, format math,
validation, parsing. Each item in §6 carries:

- **Mode**:
  - *DIRECT* - Blood already owns the decision (the C copy can be deleted and
    the existing extern op used).
  - *REPORT-RAW* - C stops deciding and reports raw fields; Blood decides
    before calling the mutating op.
  - *CALLBACK* - C invokes a Blood function pointer for the decision
    (`std.ffi.CFn`, precedent `services/dbus.blood:210-212`). Only for rare events.
  - *MIRROR* - hot path: C keeps the live code, Blood keeps a pure model and a
    native test compares both over a grid (the house idiom, e.g.
    `backend/wayland/wayland_tests.blood:799`).
- **Blood home** - existing file or a proposed new one.
- **Proof** - the exact equivalence test.

**SUSPICIOUS** - two implementations of one policy (C/C, C/Blood, or a C
function whose state machine has no model), or a place where the C code
already contains a latent bug.

**Scoring** for §6: `score = (R + G) / E`, with R = user-visible bug risk
(1-5), G = agent-friendliness gain (1-5), E = effort (1-5, 5 = XL). Ties are
broken by R, then by raw lines. Scores are judgment calls; the table shows the
inputs so they can be re-argued.

**Line numbers** are from the snapshot read (the tree was being edited by other
agents); re-anchor by function name if a file moved under you.

**Move mechanics.** C cannot call arbitrary Blood code today; the two workable
patterns are (a) Blood computes a value *before* it calls the C op, and
(b) C calls a Blood callback for rare events. Everything else is MIRROR. That
is why pure functions used on every motion event (region clamp, hit test) rank
below equally pure functions used on rare events (layer reserves, popups).

---

## 3. File inventory

| File | Lines | Plumbing | Movable |
|---|---:|---:|---:|
| `x11_core.c` | 487 | 487 | 0 |
| `x11_window.c` | 378 | 362 | 16 |
| `x11_input.c` | 256 | 230 | 26 |
| `x11_draw.c` | 456 | 456 | 0 |
| `x11_randr.c` | 357 | 302 | 55 |
| `x11_tray.c` | 83 | 83 | 0 |
| `x11_host.h` | 400 | 400 | 0 |
| `wayland_core.c` | 625 | 580 | 45 |
| `wayland_hostwin.c` | 694 | 610 | 84 |
| `wayland_surface.c` | 766 | 616 | 150 |
| `wayland_xdg.c` | 815 | 635 | 180 |
| `wayland_input.c` | 440 | 413 | 27 |
| `wayland_desktop.c` | 738 | 648 | 90 |
| `wayland_data.c` | 1,034 | 884 | 150 |
| `wayland_extra.c` | 724 | 489 | 235 |
| `wayland_render.c` | 779 | 684 | 95 |
| `wayland_bar.c` | 458 | 458 | 0 |
| `wayland_xwayland.c` | 1,734 | 1,034 | 700 |
| `wayland_window.c` | 219 | 199 | 20 |
| `wayland_drm.c` | 1,459 | 1,324 | 135 |
| `wayland_dmabuf.c` | 809 | 749 | 60 |
| `wayland_input_ext.c` | 607 | 547 | 60 |
| `wayland_desktop_ext.c` | 1,115 | 1,055 | 60 |
| `wayland_toplevel_ext.c` | 320 | 305 | 15 |
| `wayland_output_ext.c` | 374 | 349 | 25 |
| `protocols/wayland_protocols.c` | 464 | 464 | 0 |
| `wayland_tests.c` | 2,757 | 2,757 | 0 |
| `wayland_host.h` | 1,279 | 1,279 | 0 |
| `dbus_host.c` | 844 | 844 | 0 |
| **Total** | **21,471** | **19,243** | **2,228** |

---

## 4. Per-file classification

Legend: `P` plumbing, `M` movable, `S` suspicious (may be combined, e.g.
`P+S`). Line ranges are inclusive.

### 4.1 X11 host

#### `x11_host.h` (400) - all P

| Section | Lines | Class | Note |
|---|---|---:|---|
| Includes, module map | 43-61 | P | ABI/toolchain surface. |
| Wire structs `WmScreen`..`WmOutput` | 66-96 | P | Mirrored in `backend/x11/x11.blood:108-165`; layout asserts at 153-161 are the right place for them. |
| `WM_EVENT_*` enum | 99-128 | P | Mirrored by `EV_*` constants, `backend/x11/x11.blood:18-45`. |
| `WmEvent` | 136-150 | P | Flat ABI record. |
| RandR structs | 166-196 | P | ABI. |
| `WmHost` state | 202-265 | P | Connection/font/cursor/atom state: exactly what Blood must not own. |
| Prototypes | 277-371 | P | FFI surface. |
| Round-trip macros | 376-398 | P | Instrumentation via macro wrapping; no policy. |

#### `x11_core.c` (487) - all P

| Function | Lines | Class | Note |
|---|---|---:|---|
| `x_error_handler` | 17-23 | P | Xlib error policy (never exit); a WM must survive races. |
| `cstr_arg` | 31-37 | P | FFI marshaling. **S9**: byte-identical copy in `wayland_core.c:74-80`. |
| `atom_intern_cached` | 39-55 | P | xcb intern + fixed cache; the cache is C state. |
| `check_void` | 57-64 | P | xcb cookie check. |
| `wm_open` | 73-119 | P | Connection lifecycle; screen iteration. |
| `wm_close` | 122-130 | P | Resource release. |
| `wm_fd`, `wm_error_count` | 132-142 | P | Accessors. |
| round-trip counters | 146-152 | P | Instrumentation only. |
| `wm_flush` | 155-160 | P | xcb + Xlib flush. |
| `wm_screen` | 164-171 | P | ABI fill. |
| `wm_intern_atom` | 174-182 | P | Length validation + cache. |
| `wm_poll_event` | 192-487 | P | xcb event decode into `WmEvent`; pure marshaling, including the RandR/XI extension branches 429-483. |

#### `x11_input.c` (256)

| Function | Lines | Class | Note |
|---|---|---:|---|
| `fetch_keymap` | 14-40 | P | Server keymap copy. |
| `fetch_modmap` | 42-56 | P | Server modifier map copy. |
| `keysym_of` | 58-65 | P | Table indexing. |
| `wm_get_keymap` | 69-79 | P | Marshaling + metadata packing. |
| `wm_get_modifier_mapping` | 83-91 | P | Marshaling. |
| `wm_keysym_from_code` | 93-97 | P | Lazy fetch. |
| **`wm_numlock_mask`** | **100-115** | **M** | Pure scan over modmap + keysym column 0 for `XK_Num_Lock`, then `1<<mod`. Blood can compute it: `get_modifier_mapping` and `keysym_from_code` are already exposed (`backend/x11/x11.blood:405-408`; `get_modifier_mapping` is currently unused from Blood). Home: `backend/x11/x11_backend.blood`. Proof: native `x11 numlock mask matches the host table` over synthetic modmaps + the live Xvfb map. |
| `wm_grab_key`, `wm_ungrab_key` | 118-128 | P | xcb grabs. |
| `wm_grab_button`, `wm_ungrab_button` | 131-143 | P | xcb grabs. |
| `wm_grab_buttons` | 148-157 | P+S | Lock-variant loop (`{0, numlock, Caps, both}`) duplicates the locks array in `backend/x11/x11_backend.blood:1215`; the extern is never called (dead). Delete it (10 lines) or route the Blood loop through it. |
| `wm_ungrab_buttons` | 160-165 | P | Dead from Blood (no caller). |
| `wm_grab_pointer` | 168-182 | P | Grab + status reply. |
| `wm_ungrab_pointer`, `wm_allow_events`, `wm_warp_pointer`, `wm_query_pointer` | 184-214 | P | xcb requests/replies. |
| `wm_grab_server`, `wm_ungrab_server` | 216-225 | P | Server grabs. |
| `wm_xi_query_version`, `wm_xi_select_raw_motion` | 232-256 | P | XI2 setup. |

#### `x11_window.c` (378)

| Function | Lines | Class | Note |
|---|---|---:|---|
| `wm_configure`, `wm_map`, `wm_unmap`, `wm_set_border_color`, `wm_raise` | 14-48 | P | Thin xcb requests. |
| `wm_focus`, `wm_get_focus` | 52-73 | P | Focus requests + PointerRoot policy (ICCCM), no decision to move. |
| `wm_kill` | 76-79 | P | `XKillClient`. |
| **`wm_send_wm_delete`** | **83-106** | **M** | Reads `WM_PROTOCOLS`, scans for `WM_DELETE_WINDOW`, sends only when advertised. Blood can do all of it (`get_property32` + `send_client_message_slice`): decide in `backend/x11/x11_backend.blood`, delete the C helper. Proof: native `x11 wm delete is sent only when advertised` with a client that toggles the protocol atom. |
| `wm_send_client_message` | 110-125 | P | Event packing + substructure mask choice. |
| `wm_send_configure` | 128-144 | P | Synthetic ConfigureNotify. |
| `wm_send_manager_message` | 147-159 | P | XEmbed MANAGER message. |
| `wm_set_active_window` | 162-173 | P | `_NET_ACTIVE_WINDOW` property. |
| `wm_change_property32/8` | 176-191 | P | xcb property writes. |
| `wm_get_property32/8` | 195-237 | P | xcb reads + truncating copy. |
| `wm_delete_property`, `wm_select_input` | 239-243, 293-298 | P | xcb requests. |
| `wm_get_window_attributes`, `wm_query_tree`, `wm_get_geometry` | 246-290 | P | Queries into ABI structs. |
| `wm_create_bar_window`, `wm_create_overlay_window` | 305-340 | P | Window creation. |
| `wm_set_cursor` | 343-364 | P | X cursor cache + `XDefineCursor`. |
| `wm_change_save_set`, `wm_set_selection_owner` | 367-378 | P | xcb requests. |

#### `x11_draw.c` (456) - all P (Xft/FreeType/fontconfig drawing), with S tags

| Function | Lines | Class | Note |
|---|---|---:|---|
| `utf8_next` | 14-49 | P+S | Strict decoder: invalid input -> U+FFFD, consumes 1. **S6**: `wayland_bar.c:47-55` is a different, lenient decoder (`'?'`, no continuation validation). Two decoders, two behaviours. |
| `role_for_cp` | 52-58 | P+S | Nerd-Font PUA table. **S7**: identical copy `wayland_bar.c:59-65`; Rust bar text has the same policy. |
| `font_append`, `font_open_named`, `wm_fonts_load` | 64-117 | P | Xft/Fc font ownership. |
| `nomatch_contains`, `nomatch_add` | 119-133 | P+S | Bounded FIFO of unmatched codepoints. **S8**: re-implemented `wayland_bar.c:184-197`. |
| `font_for_cp` | 136-206 | P | Fontconfig fallback search; the policy (role first) is 138-152. |
| `wm_font_height`, `wm_font_ascent`, `glyph_advance`, `wm_text_width` | 209-249 | P | Xft measurement. |
| `ensure_draw_surface`, `wm_draw_begin` | 251-301 | P | Pixmap/GC/XftDraw lifetime; the xcb round-trip before Xlib drawing is a deliberate cross-connection sync. |
| `render_color`, `wm_draw_rect` | 303-327 | P | XRender color + Xft fill. |
| `wm_draw_text` | 331-356 | P | Per-scalar face selection, clip policy, advance. |
| `wm_draw_present` | 359-368 | P | `XCopyArea` + flush. |
| `channel_shift`, `wm_draw_image` | 370-425 | P | XImage channel math + alpha blend (buffer-bound; not movable without copying pixels across the FFI per frame). |
| `release_draw`, `release_fonts` | 431-456 | P | Destructors. |

#### `x11_randr.c` (357)

| Function | Lines | Class | Note |
|---|---|---:|---|
| **`mode_refresh_milli`** | **14-23** | **M** | Pure: `dot_clock*1000 / (htotal*vtotal)`, interlace x2, double-scan /2, clamp. Home: `backend/x11/x11_backend.blood`. Proof: native hook vs Blood over a grid of `(dot_clock, htotal, vtotal, flags)`. |
| `wm_outputs` | 27-127 | P | Batched output/CRTC queries; record assembly 88-114 is marshaling. |
| `wm_randr_outputs` | 136-246 | P+M | Same query shape; **222-231 free-CRTC offer** is pure policy (first unused CRTC when the head has none) -> M (10), home `backend/x11/x11_backend.blood`. |
| `wm_output_modes` | 250-289 | P | Output mode list joined against the screen's mode table (272-285 is a data join). |
| `randr_set_crtc` | 292-308 | P | One SetCrtcConfig + status. |
| **`wm_randr_apply`** | **313-357** | **P+M** | Extent computation 318-324 (pure), grow-before-enable 329-335 and shrink-after-disable 349-355 (ordering policy). Blood already builds the requests (`monitor_apply_requests`, `backend/x11/x11_backend.blood:825-863`); it can also compute the extent and pass it. M ~35, home `backend/x11/x11_backend.blood`. Proof: existing native `x11 backend randr apply roundtrip under Xvfb` plus a Blood `crtc_extent(reqs)` unit test. |

#### `x11_tray.c` (83) - all P

| Function | Lines | Class | Note |
|---|---|---:|---|
| `wm_create_tray_window` | 17-32 | P | Tray window creation. |
| `wm_reparent_window` | 35-39 | P | xcb reparent. |
| `wm_query_tree_of` | 43-57 | P | Same shape as `wm_query_tree`, different target; could share a helper but stays C. |
| `wm_get_selection_owner` | 60-68 | P | xcb query. |
| slice message forms | 73-83 | P | Length validation for the FFI shape. |

### 4.2 Wayland host

#### `wayland_host.h` (1,279) - all P

Protocol interfaces, `WmwlSurface`/`WmwlBuffer`/`WmwlHost`/`Xwl` state,
`WM_EVENT_*`/`WM_PROP_*`/role/`WM_BUF_*`/`WM_DRAW_*` enums, and the
cross-module prototypes. This is the ABI; it must stay C. The only logic is
the `NESTED_DEBUG` macro (934-936).

#### `wayland_core.c` (625)

| Function | Lines | Class | Note |
|---|---|---:|---|
| `host_handle`, `host_of` | 16-22 | P | Handle validation. |
| `now_ms`, `now_ns`, `mark_dirty` | 24-35 | P | Clock/flag primitives. |
| `nested_debug_enabled` | 38-45 | P | Env cache. |
| `push_event`, `pop_event`, `event_new` | 46-71 | P | Ring buffer; C-owned because C produces events. Overflow drop policy is 6 lines and counted by `dropped_events`. |
| `cstr_arg` | 74-80 | P | **S9** duplicate of `x11_core.c:31-37`. |
| `surface_by_id`, `bar_by_id`, `surface_client` | 86-104 | P | Lookup over `wl_list`. |
| **`bar_at`** | **106-112** | **M** | Pure rectangle test over the bar table. |
| **`surface_visible_at`** | **114-120** | **M** | Pure visibility predicate (mapped/layer/popup/lock + buffer + rect). |
| **`surface_at`** | **123-147** | **M** | Pure z-order policy: bars occlude; overlay/top layers 3,2; toplevels topmost-first; popups newest-first; bottom/background 1,0. This is the click-routing policy. |
| **`window_at`** | **149-154** | **M** | Composition of the two. |
| `output_res_for_client`, `output_send_mode` | 156-171 | P | Protocol send. |
| `output_*`, `host_disconnect`, `display_setup/teardown`, `host_reset` | 178-364 | P | Resource lifecycle. |
| `child_env_apply/restore` | 384-418 | P | Env mutation; the *policy* (nested sets WAYLAND_DISPLAY, clears DISPLAY) is 20 lines but needs `setenv`/`unsetenv`, which the Host Env service does not expose (STATUS.md:64-65). |
| `wmwl_open`, `wmwl_open_headless`, `wmwl_close` | 420-516 | P | Lifecycle; ordering comments encode real constraints (parent connect first; child env after EGL). |
| `wmwl_fd`, `wmwl_flush`, `wmwl_socket_name`, `wmwl_screen` | 518-551 | P | Accessors. |
| `pump`, round-trip counters | 553-575 | P | Event-loop dispatch. |
| `wmwl_poll_event`, `wmwl_output_scale`, `wmwl_outputs` | 577-604 | P | Pump + ABI record fill (single synthetic output). |
| `wmwl_test_child_env` | 607-625 | P | Test hook. |

Movable: 7+7+25+6 = 45. Mode: CALLBACK for hover routing (hot) -> realistically
MIRROR; the z-order function itself can be a Blood model tested against a C
snapshot hook.

#### `wayland_hostwin.c` (694)

| Function | Lines | Class | Note |
|---|---|---:|---|
| `host_pump_once` | 49-64 | P | Parent display pump. |
| `host_registry_global(_remove)` | 70-98 | P | Parent compat table. |
| **`make_cursor_pixels`** | **105-127** | **M** | Pure software cursor bitmap (crosshair/fleur/arrows). Could be a Blood `[u8]` generator passed to a new `set_cursor_pixels` op (CALLBACK, rare). Home `backend/wayland/wayland.blood`. |
| `host_cursor_apply` | 131-140 | P | wl_surface attach/commit + `wl_pointer_set_cursor`. |
| `host_ensure_cursor` | 142-203 | P | Theme load, fallback chain, shm buffer. |
| **`host_key`** | **204-247** | **P+M** | Sends xkb state and protocol events (P), but the routing policy is pure: lock -> forward only; popup grab + Escape -> dismiss; shortcuts-inhibited target -> forward only; else WM event + forward. ~20 M. Blood already has `lock_focus_allowed`. Mode CALLBACK (`key_route(...) -> action`) - per key event, acceptable. Home `backend/wayland/wayland.blood`. |
| **`host_pointer_motion`** | **249-285** | **P+M** | Motion coalescing (overwrite newest queued MOTION, 262-274) is queue policy; hover enter/leave tracking (275-280) is pure window-under-pointer policy. ~15 M. Home `backend/wayland/wayland.blood` (runtime already consumes Enter/Leave). |
| **`x11_button_of`** | **290-305** | **M** | Pure evdev->X11 detail table (`BTN_LEFT`..`BTN_EXTRA`, range fallback, clamp 255). Used by both nested and DRM paths. Home `backend/wayland/wayland.blood`. REPORT-RAW: carry evdev in `WmwlEvent.code` and map in `wmwl_event_to_backend`. Proof: native test over all evdev codes vs the C hook. |
| `host_pointer_button` | 307-337 | P+M | Popup-grab dismiss policy (313-323, ~10 M): a press outside the grab tree dismisses and is swallowed. Needs C tree state; keep C or callback. |
| `host_kb_keymap` | 341-359 | P | Keymap import. |
| `host_kb_enter/leave/key/modifiers/repeat_info` | 361-396 | P | Protocol dispatch. |
| `host_ptr_*` | 407-441 | P | Parent pointer listeners. |
| `host_output_*` | 455-500 | P | Registry output events; scale forwarding 471-488 (P, ~10 policy lines). |
| `host_seat_capabilities`, `host_seat_name` | 502-524 | P | Seat bind. |
| `host_xdg_*` | 528-589 | P | Parent window; configure clamp 547-566 (min 64) is trivial policy. |
| `host_fd_cb`, `host_connect` | 593-685 | P | EGL window/context/surface bring-up. |
| `wmwl_set_cursor` | 687-694 | P | Cache + apply. |

Movable: 23 + 20 + 15 + 16 + 10 = 84.

#### `wayland_surface.c` (766)

| Function | Lines | Class | Note |
|---|---|---:|---|
| `frame_callback_resource_destroy`, `surface_send_frame_done` | 24-37 | P | Callback list. |
| `stack_remove`, `layer_remove`, `popup_remove`, `focus_clear_if`, `surface_emit_destroy` | 39-75 | P | List/state bookkeeping. |
| `surface_detach_buffer`, `surface_free`, `surface_resource_destroy` | 77-197 | P | Teardown ordering (documented: role objects before surface). |
| `surface_destroy_req` | 201 | P | |
| `surface_attach_req` | 206-252 | P+S | Held/pending buffer bookkeeping (~30 lines of logic). The release-on-replace rules are subtle; see §5. |
| `surface_damage_req`, `surface_frame_req` | 254-278 | P | |
| `surface_set_opaque_region/input_region/transform` | 280-292 | P | Stubs. |
| `surface_set_buffer_scale` | 294-299 | P | |
| `surface_damage_buffer`, `surface_offset` | 301-310 | P | |
| `layer_surface_configure_send` | 312-323 | P | Protocol send + state record. |
| **`surface_scale`, `surface_geo_x/y`, `wm_logical_size`, `surface_logical_w/h`** | **326-350** | **M** | Pure size policy. Already mirrored in `backend/wayland/wayland.blood:956-962` and cross-checked by native `wayland host mirrors shm bounds and geometry selection` (`backend/wayland/wayland_tests.blood:1065`). Remaining move needs an ABI change (C must ask). ~15 lines. |
| **`layer_surface_place`** | **352-368** | **M** | Pure anchor/margin placement (top/bottom/left/right/centre). Home `backend/wayland/wayland.blood`. CALLBACK at layer commit (rare). |
| **`surface_commit_req`** | **370-514** | **M+S** | The map/unmap lifecycle state machine: geometry latch, ext hold (fifo/commit-timing) buffer swap, first-commit -> MAP_REQUEST, wm-mapped + buffer -> Expose, buffer withdrawn -> UNMAP + state reset, popup list append, lock sizing, layer configure/place, xwl serial latch, sync latch. ~80 lines of logic. No Blood model exists. |
| `compositor_create_surface` | 530-565 | P | Allocation + defaults. |
| `region_append` | 572-586 | P+M | Growable rect array in C; the append itself is trivial, but the rect list is pure data (M ~14 if Blood owned the list). |
| `region_add` | 588-593 | P | |
| **`region_subtract`** | **597-620** | **M** | Pure rectangle subtraction (up to 4 remainder pieces per intersecting rect). 24 lines, exactly the kind of algorithm that should be property-tested in Blood. Home `core/types.blood` (rect algebra) or `backend/wayland/wayland.blood`. MIRROR or move the list ownership to Blood. |
| `region_resource_destroy`, `compositor_create_region`, `compositor_bind` | 622-664 | P | |
| `subsurface_*` | 670-713 | P | Role/list state; `set_position` stores x/y. |
| `subcompositor_get_subsurface` | 715-739 | P | Role validation (policy ~10 lines, protocol errors). |
| `subcompositor_bind` | 751-759 | P | |
| `wmwl_test_geometry_select` | 762-765 | P | Test hook for the mirror. |

Movable: 15 + 17 + 80 + 14 + 24 = 150.

#### `wayland_xdg.c` (815)

| Function | Lines | Class | Note |
|---|---|---:|---|
| **`toplevel_configure_send`** | **13-32** | **M** | Builds the xdg state array from `state_fullscreen/maximized/activated` (pure decision, 8 lines) then sends. Home `backend/wayland/wayland.blood`. |
| `xdg_toplevel_destroy_req` | 44-47 | P | |
| `srv_xdg_toplevel_set_parent/title/app_id` | 49-83 | P | Store + push PROPERTY event. |
| `show_window_menu`, `move`, `resize` | 85-99 | P | Stubs (TODO). |
| `set_max_size/min_size` | 101-121 | P | Store + event. |
| `xdg_toplevel_request`, set/unset maximized/fullscreen/minimized | 123-158 | P | Push CONFIGURE_REQUEST. |
| `xdg_toplevel_impl`, `xdg_toplevel_resource_destroy` | 160-191 | P | |
| `xdg_popup_destroy_req` | 193-196 | P | |
| **`popup_place`** | **200-220** | **M** | Parent-relative target computation + solver result + surface rect. Uses the already-mirrored solver. Home `backend/wayland/wayland.blood`. CALLBACK at map/reposition (rare). |
| `popup_configure_send` | 222-230 | P | |
| **`popup_root`** | **232-236** | **M** | Pure chain walk (5). |
| **`popup_within_grab`** | **239-248** | **M** | Pure tree membership (10): popup chain + subsurfaces. |
| `popup_grab_end`, `popup_grab_forget` | 252-270 | P | Grab teardown + focus updates. |
| `popup_dismiss`, `popup_dismiss_tree` | 272-285 | P+M | Tree walk is pure (6). |
| `popup_reactive_update` | 288-296 | P | |
| `srv_xdg_popup_grab` | 298-314 | P | Serial validation policy (5). |
| `srv_xdg_popup_reposition` | 316-326 | P | |
| `xdg_popup_impl`, `xdg_popup_resource_destroy` | 328-344 | P | |
| `xdg_surface_destroy_req`, `get_toplevel` | 346-368 | P | Role policy. |
| `srv_xdg_surface_get_popup` | 370-402 | P+S | Positioner validation 379-383 duplicates `XdgPositioner.valid` (`backend/wayland/wayland.blood:455-459`) but is weaker (no enum range check). |
| `set_window_geometry` | 404-419 | P | Validation + pending. |
| `ack_configure` | 421-432 | P+S | `serial > s->configure_serial` (427) is a wrap-around-unsafe comparison; see §5. |
| `xdg_surface_impl`, `xdg_surface_resource_destroy` | 434-459 | P | |
| **`pos_has_edge`, `pos_invert_x/y`, `positioner_geometry`, `positioner_solve`** | **472-612** | **M+S** | 141 lines, already mirrored in `backend/wayland/wayland.blood:462-595` and cross-checked by native `wayland positioner solver matches the host` (648 cases). The duplication is the risk; the test mitigates it. Moving the live path needs a CALLBACK per popup place (rare). |
| `positioner_of`, setters | 614-701 | P | Validation policy (~30) partially duplicates Blood `valid()`. |
| `xdg_positioner_impl`, resource destroy | 702-717 | P | |
| `xdg_wm_base_*`, `get_xdg_surface`, `pong`, `bind` | 719-781 | P | |
| `wmwl_test_positioner_solve` | 788-815 | P | Test hook. |

Movable: 8 + 16 + 5 + 10 + 6 + 135 = 180.

#### `wayland_input.c` (440)

| Function | Lines | Class | Note |
|---|---|---:|---|
| **`x11_mods_of`** | **15-30** | **M** | Pure xkb-state -> X11 mask table (Shift/Caps/Ctrl/Mod1/Mod2-minus-Num/Mod3/Mod4/Mod5). Used by nested and DRM input paths. Home `backend/wayland/wayland.blood`. REPORT-RAW needs a raw-mod field or a C hook taking 8 booleans; proof over all 256 combinations. |
| `keymap_refresh_string`, `keymap_set`, `xkb_init_default` | 32-69 | P | xkb lifetime + env rules. |
| `send_keymap_to` | 75-87 | P | memfd + fd passing. |
| **`input_keyboard_target`** | **91-96** | **M** | Pure precedence: session lock > popup grab > focused. Duplicates `lock_keyboard_target` partially (`backend/wayland/wayland.blood:885-887`). |
| **`input_pointer_target`** | **98-102** | **M** | Same precedence + hit test. |
| `surface_focus_leave` | 108-123 | P | Leave-before-destroy (the bug documented by native `wayland focus leave is sent once with a real surface`). |
| `keyboard_focus_update`, `pointer_focus_update` | 127-185 | P | Per-resource enter/leave/motion sends; target from above. Coordinate math 171-181 is 6 lines. |
| `pointer_button_send`, `key_send_to_focus`, `modifiers_send` | 187-227 | P | |
| keyboard/pointer/touch resource handlers | 233-288 | P | |
| `seat_get_pointer`, `seat_get_keyboard`, `seat_get_touch` | 290-363 | P | Initial enter policy (~8). |
| `seat_release_req`, `seat_impl`, `seat_bind` | 365-387 | P | |
| `xkb_teardown` | 388-398 | P | |
| `wmwl_pointer_location` | 399-405 | P | |
| `wmwl_numlock_mask` | 407-410 | P | Deliberate 0 (NumLock stripped in `x11_mods_of`). |
| `wmwl_warp_pointer` | 412-417 | P | Unsupported by design. |
| `wmwl_test_inject_*`, `wmwl_test_seat_caps` | 419-440 | P | Test hooks. |

Movable: 16 + 6 + 5 = 27.

#### `wayland_input_ext.c` (607)

| Function | Lines | Class | Note |
|---|---|---:|---|
| `region_of`, `region_copy` | 28-39 | P | Resource unwrap + bounded copy. |
| **`point_in_rect`** | **41-43** | **M** | 3 lines. |
| **`region_clamp`** | **47-71** | **M** | 25 lines: inside test, else nearest rectangle by squared distance, clamp. Pure. Used per motion (MIRROR) unless confine moves entirely. Home `backend/wayland/wayland.blood`. Proof: native hook vs Blood over generated rect lists + points (property test in the VM over the Blood side, cross-check native). |
| `constraint_resource_destroy` | 84-99 | P | Unhide cursor, clear surface back-refs. |
| `constraint_destroy_req`, `set_cursor_hint`, `set_region` | 101-122 | P | |
| locked/confined impls | 124-133 | P | |
| `constraints_destroy_req` | 135-138 | P | |
| **`constraint_target`** | **142-146** | **M** | Pure precedence (5). |
| **`pointer_lock_surface`** | **148-151** | **M** | Pure predicate (4). |
| `constraint_common` | 153-188 | P | Object creation + already-constrained policy. |
| `constraints_lock/confine`, impl | 190-208 | P | |
| **`pointer_constraints_filter`** | **212-223** | **M** | Coordinate translation + clamp + locked flag (~10). Hot path. |
| relative pointer machinery | 229-296 | P | Resource/list lifetime. |
| warp machinery | 302-340 | P | Serial validation + coordinate clamp (10 policy lines). |
| shortcuts inhibitor | 346-388 | P | |
| virtual keyboard | 394-452 | P | Keymap import; modifiers forward. |
| virtual pointer | 458-558 | P | `motion_absolute` mapping 471-480 (5 math lines). |
| binds, `input_ext_register` | 564-607 | P | |

Movable: 3 + 25 + 5 + 4 + 10 + 10 = 57 (~60).

#### `wayland_desktop.c` (738)

| Function | Lines | Class | Note |
|---|---|---:|---|
| layer surface setters/ack/destroy/set_layer | 17-79 | P | State store. |
| `layer_surface_impl`, resource destroy, `get_layer_surface` | 81-123 | P | Role policy. |
| `layer_shell_destroy_req`, impl, bind | 125-143 | P | |
| **`idle_elapsed`** | **173-175** | **M** | 3 lines (mirror `idle_remaining`, `backend/wayland/wayland.blood:677-680`). |
| **`idle_timer_arm`** | **177-183** | **M** | 6 lines: remaining = timeout - elapsed, min 1 ms. Blood `idle_remaining` is the same formula and is dead in production. |
| **`idle_timer_cb`** | **185-199** | **M** | 12 lines: `idle_step` decides idled vs rearm. |
| `idle_activity` | 202-212 | P | Reset + resume loop. |
| **`idle_sync`** | **214-230** | **M** | Count live inhibitors -> inhibited, disarm/rearm. Policy ~10. |
| `idle_surface_gone` | 234-243 | P | Back-ref clearing. |
| idle inhibitor handlers | 245-290 | P | |
| idle notification handlers | 292-342 | P | Timer source creation. |
| **`lock_update_focus`** | **355-366** | **M** | First usable lock surface becomes focus; then keyboard/pointer update. Blood has `lock_keyboard_target`/`lock_focus_allowed` (`backend/wayland/wayland.blood:885-894`), dead in production. |
| `touch_cancel_all` | 368-373 | P | |
| `session_lock_enter` | 375-390 | P+M | Cancels grab/drag/touch (~10 policy), then focus. |
| `session_lock_leave` | 392-403 | P | |
| lock surface handlers | 405-436 | P | Serial validation, focus update. |
| `session_lock_get_surface` | 438-474 | P | One-per-output policy, role checks. |
| unlock/destroy/resource destroy | 476-499 | P | |
| `session_lock_manager_lock` | 501-520 | P | Single-lock policy. |
| manager handlers, bind | 522-537 | P | |
| screencopy frame handlers | 559-632 | P | |
| `screencopy_copy_common` | 566-609 | P | Buffer validation + RGBA->BGRX swizzle (590-601, 12 lines buffer-bound). |
| `screencopy_start` | 634-666 | P+M | Region clamp 637-646 is pure (10 lines; Blood has `capture_*` helpers but no clamp). |
| screencopy output/manager handlers, bind | 668-697 | P | |
| **`wmwl_exclusive_reserves`** | **700-725** | **M+S** | 26 lines: per layer surface, edge priority top/bottom/left/right (duplicates `layer_reserve_edge`, `backend/wayland/wayland.blood:625-631`) and amount = exclusive>0 ? exclusive : size, plus margin. This is the live policy; the Blood mirror is dead. |
| `wmwl_session_locked`, `wmwl_idle_inhibited` | 727-737 | P | Accessors. |

Movable: 3+6+12+10+10+10 = 51 for idle/lock, +26 reserves +10 clamp = ~90.

#### `wayland_data.c` (1,034)

| Function | Lines | Class | Note |
|---|---|---:|---|
| `mime_add` | 54-66 | P | Growable string array in C state. |
| **`mime_offered`** | **68-78** | **M+S** | Matching policy: exact, or offered has `;` and its prefix equals the request. Blood `mime_matches` (`backend/wayland/wayland.blood:972-978`) is different: split both on `;` and compare the first component. For offered `text/plain` vs requested `text/plain;charset=utf-8`, C says no, Blood says yes. One of them is wrong. |
| `source_send`, `source_cancelled` | 81-115 | P | Protocol switch tables. |
| `data_offer_resource_destroy`, `data_source_cancelled`, `wm_selection_clear` | 117-138 | P | |
| `offer_send_mime`, `device_send_*`, `offer_interface_of`, `data_offer_events` | 142-195 | P | |
| `clipboard_send_to`, `primary_send_to` | 199-244 | P | Offer creation. |
| **`selection_broadcast`** | **246-265** | **M** | Which device kinds receive primary (`kind < WM_DATA_EXT_CONTROL`, 254) and the except-client rule. ~15. |
| **`selection_set`** | **267-282** | **M** | Ownership replace + cancel old. Blood `selection_step` (`backend/x11/xwayland.blood:178-200`) models a related machine. ~10. |
| source request handlers, impl | 286-303 | P | |
| **`data_source_resource_destroy`** | **305-335** | **M** | 30 lines of ownership cleanup: clear sources, broadcast, mark xwl push, free mimes. Policy-heavy and duplicated with `selection_set` + `wm_selection_clear`. |
| `data_device_start_drag` | 339-353 | P | Drag start record. |
| **`selection_client_set`** | **356-371** | **M** | Set/clear clipboard ownership + broadcast (~12). |
| **`selection_client_set_primary`** | **373-386** | **M** | Same for primary (~10). |
| `data_device_set_selection`, release | 388-397 | P | |
| `device_for_client` | 401-408 | P | |
| `drag_offer_create` | 410-430 | P | Offer resource. |
| **`drag_motion`** | **432-465** | **M** | Focus-change state machine: same target -> motion; else leave old, destroy old offer, enter new, create offer, send target. ~25. |
| **`drag_drop`** | **467-488** | **M** | Drop/cancel/finish ordering (~15). |
| `data_device_impl`, resource destroy | 489-500 | P | |
| offer handlers | 504-561 | P | |
| manager/source/device handlers | 565-617 | P | |
| primary selection handlers | 621-722 | P | `primary_device_set_selection` 634-650 duplicates 373-386 (~12 M). |
| `wmwl_selection_owner`, `wmwl_selection_mimes` | 734-761 | P | Query/marshal. |
| `selection_transfer` | 766-796 | P+S | Poll loop dispatching the server while waiting for a client's fd (bounded 2 s). Re-entrancy into protocol handlers; see §5. |
| `wmwl_selection_read` | 798-816 | P | |
| **`wmwl_selection_write`** | **818-842** | **M** | WM-owned selection policy (~12): clear, own, cancel client source, broadcast. |
| data-control handlers | 857-1034 | P | Resource/protocol tables; no policy beyond plumbing. |

Movable: 11+15+10+30+12+10+25+15+12+12 = 152 (~150).

#### `wayland_extra.c` (724)

| Function | Lines | Class | Note |
|---|---|---:|---|
| decoration handlers | 11-80 | P | Always answer client-side. Blood has `decoration_negotiated_mode` (pure, tested). |
| activation token ring | 84-196 | P+M | `activation_token_commit` 117-131 is the ring policy (~15) modeled by `activation_step` (`backend/wayland/wayland.blood:841-853`, dead in production). `activation_lookup` 157-164 is a pure scan (8). |
| **cursor shape tables and mappings** | **198-433** | **M+S** | `cursor_shape_host` 211-245 (35), `WCUR_*` enum 252-259 (8), `wcursor_names` 263-293 (31), `cursor_kind_clamp` 295-297, `cursor_kind_name` 299-301, `cursor_kind_host` 304-374 (71), `cursor_kind_builtin` 377-386 (10). All already mirrored in `backend/wayland/wayland.blood:706-824` with native cross-checks. ~200 lines of pure table. |
| **`fractional_scale_value`** | **452-455** | **M** | 4 lines, mirrored (`backend/wayland/wayland.blood:827-830`), tested. |
| fractional scale handlers | 435-494 | P | |
| text-input handlers | 496-606 | P+M | `text_input_commit` 552-567 (~16) duplicates `text_input_step` (`backend/wayland/wayland.blood:864-872`, dead in production). |
| toplevel icon handlers | 608-674 | P | Accepted and ignored. |
| test hooks | 676-724 | P | Mirrors for the cross-checks (these disappear when the C copies do). |

Movable: 15 + 8 + 200 + 4 + 16 = 243 (~235).

#### `wayland_render.c` (779)

| Function | Lines | Class | Note |
|---|---|---:|---|
| `buffer_send_release` | 28-32 | P | Release bookkeeping. |
| `buffer_gl_free`, `pool_unref` | 34-50 | P | GL texture/pool lifetime. |
| `buffer_resource_destroy` | 52-66 | P | |
| buffer handlers, impl | 68-75 | P | |
| shm pool handlers | 77-86 | P | |
| **`shm_buffer_fits`** | **92-98** | **M** | 7 lines; already mirrored (`backend/wayland/wayland.blood:946-951`) and cross-checked (native `wayland host mirrors shm bounds and geometry selection`). |
| `shm_pool_create_buffer` | 100-142 | P | Validation policy (stride >= w*4, format whitelist) is protocol enforcement. |
| `shm_pool_resize`, impl, `shm_create_pool`, bind | 144-215 | P | fd/mmap lifetime. |
| shaders, `compile_shader`, `gl_init`, `gl_init_headless`, `gl_ensure` | 224-366 | P | GL/EGL. |
| `draw_quad_uv`, `draw_quad`, `draw_solid` | 368-425 | P | GL. |
| `buffer_texture` | 427-481 | P | GL upload + stride repack. |
| **`buffer_draw_mode`** | **489-494** | **M** | 6 lines, format->mode table; mirrored via `wmwl_test_buffer_mode` and native `wayland buffer draw modes distinguish shm from dmabuf`. |
| **`draw_surface_quad`** | **496-539** | **M** | Viewport source/dest math (u/v in texel space), geometry offset, clip rect selection 517-536. ~30 pure lines around one GL call. Hot path -> MIRROR. |
| **`draw_surface_tree`** | **541-560** | **M** | Draw order policy: border rect, surface, subsurfaces. ~10. |
| **`render_scene`** | **565-618** | **M** | Scene z-order: background layers 0-1, toplevels bottom-up, popups, overlay layers 2-3, bars on top; lock surfaces replace everything. ~20 policy lines, duplicated in `drm_render` (below). |
| `host_frame_done`, listener | 620-627 | P | |
| **`render`** | **629-694** | **P+M** | Frame pacing policy ~20: one frame in flight, timeout, rate limit at half a refresh, tearing bypass, dirty retention on sync block. A pure `present_allowed(now, last, pending_since, pending, tearing) -> bool` is testable in Blood. |
| `wmwl_capture_rgba` | 695-701 | P | |
| test hooks | 706-721 | P | |
| `capture_scene_rgba` | 729-778 | P | FBO + read + row flip copy (row selection ~10, mirrored by `capture_row_offset` in Blood, dead). |

Movable: 7 + 6 + 30 + 10 + 20 + 20 = 93 (~95).

#### `wayland_bar.c` (458) - all P (FreeType/fontconfig text raster)

| Function | Lines | Class | Note |
|---|---|---:|---|
| `blend_argb`, `bar_fill` | 18-45 | P | Software alpha blend into the bar pixel buffer. |
| `utf8_next` | 47-55 | P+S | **S6**: lenient decoder, different from `x11_draw.c:14-49`. |
| `role_for_cp` | 59-65 | P+S | **S7**: third copy of the PUA table (with `x11_draw.c`). |
| `bar_draw_text`, `text_advance` | 67-108 | P | Glyph raster + advances. |
| face loading/fallback machinery | 110-273 | P | Fontconfig/FreeType ownership and caches; `face_for_cp` 258-273 chooses role order (policy ~10). |
| `wmwl_create_bar`, `draw_begin`, `draw_rect`, `draw_text`, `draw_image`, `draw_present` | 277-364 | P | Host entry points. |
| `wmwl_fonts_load`, `text_width`, `font_height/ascent` | 366-416 | P | |
| test helpers | 421-457 | P | |

#### `wayland_hostwin.c` note

Already covered above.

#### `wayland_xwayland.c` (1,734)

This is the largest policy cluster. The file splits into the XWM (X11 window
manager over Xwayland) plus the Xwayland process lifecycle and the clipboard
bridge.

| Function | Lines | Class | Note |
|---|---|---:|---|
| atom name table | 28-38 | P | 31 names; Blood has its own atom set for the root X11 connection (`backend/x11/x11_backend.blood:110-137`) - separate servers, so separate interns. |
| `xwl_win_by_id`, `xwl_win_by_xid`, `xwl_win_alloc`, `xwl_win_remove` | 48-80 | P | Window table. |
| `xwl_surface_for_xid` | 85-105 | P | `_WL_SURFACE_ID` query. |
| `xwl_surface_gone` | 108-112 | P | Back-ref clear. |
| xwayland-shell handlers | 130-181 | P | Serial staging. |
| `xwl_surface_for_serial` | 184-191 | P | Scan. |
| **`xwl_surface_serial_committed`** | **194-206** | **P+M** | Association policy: match serial, adopt id, show or place depending on managed/mapped. |
| **`xwl_window_serial_set`** | **209-220** | **P+M** | Reverse direction of the same policy (duplicated with 194-206). |
| `xwl_set_wm_state` | 222-230 | P+S | Writes WM_STATE directly; Blood `wm_state_step` (`backend/x11/xwayland.blood:129-137`) is the tested ICCCM table and is dead. |
| `xwl_get_cardinal`, `xwl_get_window_prop`, `xwl_get_text_prop` | 234-281 | P | xcb reads. |
| **`xwl_refresh_props`** | **283-335** | **P+M** | Title fallback (`_NET_WM_NAME` then `WM_NAME`), WM_CLASS instance\0class preference, transient, pid, min/max hints, `_NET_WM_STATE` flags. Parsing policy ~50, protocol reads ~50. Blood has related decoders for the root X11 connection (`backend/x11/x11_backend.blood:325-453`) but not for this connection. |
| **`xwl_refresh_geometry`** | **337-348** | **P** | Query + store. |
| `xwl_select_window_events` | 350-354 | P | |
| `xwl_surface_place/show/hide` | 357-387 | P | Stack membership + dirty. |
| **`xwl_associate`** | **389-401** | **P+M** | Surface association policy (serial or legacy id), id adoption, show/place. |
| `xwl_set_active_prop` | 405-410 | P | |
| `xwl_set_input_focus` | 412-423 | P | Focus request dedupe. |
| **`focus_surface_set`** | **426-439** | **S** | Duplicates `wmwl_focus` (`wayland_window.c:96-124`) minus the session-lock check and toplevel-ext updates. Two focus functions. |
| **`xwl_configure_x_window`** | **443-452** | P | xcb configure. |
| **`xwl_handle_client_message`** | **454-521** | **P+M+S** | Atom dispatch: WM_CHANGE_STATE -> minimize, `_NET_WM_STATE` -> slots (inline 2/3/4; no modal, no action validation; Blood has `net_wm_state_slot` and `xwl_net_wm_state_action_valid`), WL_SURFACE_SERIAL / WL_SURFACE_ID association, `_NET_ACTIVE_WINDOW`, `_NET_CLOSE_WINDOW`. ~25 policy. |
| `xwl_handle_property` | 523-550 | P+M | Refresh + map property to WM_PROP_ID_* (10). |
| `xwl_handle_create_notify` | 556-562 | P | Early tracking (comment explains why). |
| **`xwl_handle_map_request`** | **564-613** | **P+M+S** | 50 lines: override-redirect path, managed/remap path (re-map in place + focus + expose), otherwise MAP_REQUEST. The managed flags are the XWM state machine. |
| **`xwl_handle_map_notify`** | **615-642** | **P+M** | Override map without request, launcher focus (633-641: hardcoded list + `strcasestr` substring match; Blood `override_redirect_takes_focus` is prefix + lowercase). ~10 policy, divergent. |
| **`xwl_handle_unmap_notify`** | **644-662** | **P+M** | `ignore_unmap` bookkeeping, managed withdrawal, WM_STATE write, UNMAP event. ~12. |
| `xwl_handle_destroy_notify` | 664-673 | P+M | Destroy event vs hide (8). |
| **`xwl_handle_configure_request`** | **675-704** | **P+M** | Managed -> forward to WM; unmanaged -> grant exactly (value-mask copy loop, ~20). |
| `xwl_handle_focus_in` | 706-714 | P+M | Ignore our own focus, forward client focus (8). |
| clipboard bridge: data set/clear | 718-737 | P | Stored bytes. |
| **clipboard: install/check/serve/push** | **740-897** | **P+M+S** | ~150 lines of selection state machine (owner change detection, retry UTF8->TEXT, wayland install, X11 serve, push). Blood `selection_step` (`backend/x11/xwayland.blood:178-200`) models it and is dead. |
| `xwl_process_pending` | 900-911 | P | Deferred work flags. |
| `xwl_sel_timer_cb` | 913-918 | P | Poll timer. |
| `xwl_handle_event` | 922-939 | P | Dispatch table. |
| `xwl_xcb_cb` | 941-957 | P | xcb pump. |
| **`xwl_release_display`** | **961-979** | **P** | Socket/lock cleanup. |
| **`xwl_reserve_display`** | **981-1041** | **P+M** | 60 lines: scan :0..:63, O_EXCL lock, stale-lock detection by pid liveness, write pid, bind unix + abstract sockets. The pure policy (~25) has Blood counterparts: `parse_display_number`, `display_lock_path`, `display_socket_path`, `display_env` (`backend/x11/xwayland.blood:29-60`), all dead in production. Syscalls stay C. |
| `xwl_listen_cb` decl, `xwl_displayfd_cb` | 1043-1086 | P+M | Parses `:N` with `sscanf`/`atoi` (1054) instead of the tested Blood parser. |
| `xwl_close_fd`, `xwl_stop` | 1088-1137 | P | Process/connection teardown, destroy events for managed windows. |
| `xwl_start` | 1139-1230 | P | fork/exec Xwayland with displayfd/listenfd/wm fds. |
| `xwl_listen_cb` | 1232-1238 | P | |
| `xwl_setup_conn` | 1242-1287 | P | Atom intern, substructure redirect, WM_S0 selection, composite redirect. |
| `xwl_init`, `xwl_shutdown` | 1289-1311 | P | |
| `xwl_configure_win`, `xwl_map_win`, `xwl_unmap_win`, `xwl_raise_win`, `xwl_focus_win`, `xwl_kill_win`, `xwl_close_win` | 1315-1396 | P | Mirror of the WM-side window ops for the Xwayland window table. |
| `xwl_net_wm_state_update` | 1399-1419 | P | Atom add/remove on the property. |
| `xwl_set_fullscreen_win`, `xwl_set_maximized_win`, `xwl_set_border_win` | 1421-1442 | P | |
| **`xwl_read_props_win`** | **1444-1467** | **P+M** | Assembles `WmwlProps` (flags from state, parent translation, title/app_id). Blood has `wmwl_props_to_window_props` but the flag assembly happens here; a `WindowProps` equivalent exists for X11 in Blood. ~20 data policy. |
| `wmwl_x11_display`, `wmwl_x11_ready`, `wmwl_x11_start`, `wmwl_x11_stop` | 1472-1500 | P | Accessors. |
| `xwl_ensure_ready` | 1503-1513 | P | Blocking ready wait. |
| `xwl_run_child` | 1518-1581 | P | Test helper: fork, feed stdin, collect stdout while pumping. |
| `wmwl_test_xwayland_clipboard` | 1587-1625 | P | Native test. |
| `wmwl_test_xwayland_input` | 1632-1719 | P | Native test. |
| `wmwl_test_xwayland_restart` | 1724-1733 | P | Native test. |

Movable (policy only, excluding sends/queries): roughly 700 total, of which
~120 can move without new ABI (decode/classify tables), ~400 need XWM request
ops or callbacks, and ~180 are clipboard state that belongs with
`backend/x11/xwayland.blood`.

#### `wayland_window.c` (219)

| Function | Lines | Class | Note |
|---|---|---:|---|
| `wmwl_configure` | 13-31 | P | Store rect; send configure on size change. |
| `wmwl_map`, `wmwl_unmap`, `wmwl_raise` | 33-94 | P | Stack membership. |
| **`wmwl_focus`** | **96-124** | **P+S** | Focus policy: reject while locked; clear X input focus when focusing a non-X11 target; deactivate old, activate new, configure, toplevel-ext state, keyboard update. Duplicated in `focus_surface_set` (`wayland_xwayland.c:426-439`). ~15 M. |
| `wmwl_kill`, `wmwl_close_win`, `wmwl_set_fullscreen`, `wmwl_set_maximized`, `wmwl_set_border` | 126-188 | P | Effect application. |
| **`wmwl_read_props`** | **190-219** | **P+M** | Assembles `WmwlProps` from surface state (flags, title/app_id copy). Data marshaling with a small policy (~10): `TRANSIENT` from parent, `DIALOG` from hint, `MAXIMIZED` only when both axes. |

Movable: ~20.

#### `wayland_drm.c` (1,459)

| Function | Lines | Class | Note |
|---|---|---:|---|
| session queue push | 216-221 | P | Ring in C state. |
| seat enable/disable callbacks | 227-260 | P | libseat + libinput suspend/resume; retire in-flight flips (10 lines logic). |
| seat listener, dispatch | 257-270 | P | |
| device tracking | 274-311 | P | Seat-owned fds. |
| **`drm_lid_aggregate`** | **315-324`** | **M** | 10 lines: any known switch, closed if any closed, else -1. Blood `LidPolicyState.evaluate` (`backend/drm/wayland_drm.blood:594-611`) is the next layer; aggregation could move if C reported per-device states. |
| `drm_lid_by_sysname`, `drm_lid_initial/device_added/removed/switch` | 326-371 | P | Device bookkeeping. |
| libinput open/close callbacks | 375-402 | P | Seat fds + lid snapshot ioctl. |
| **`drm_caps_of`** | **406-414** | **M** (data) | libinput caps -> WMDRM_CAP_* bits. Table, 8 lines. Blood consumes the bits (`drm_device_type_key`). |
| `drm_apply_config_to_device` | 416-435 | P | libinput setters (values come from Blood). |
| `drm_prop_id` | 439-454 | P | DRM property discovery. |
| **`drm_connector_type_name`** | **458-475** | **M** | Pure switch table (18). |
| **`drm_connector_internal`** | **477-480** | **M** | Pure (4). |
| **`drm_best_mode_index`** | **482-495** | **M+S** | 14 lines; same comparator as `drm_best_mode` (`backend/drm/wayland_drm.blood:96-112`), no cross-check. |
| `drm_discover_planes` | 497-536 | P | ioctls + property ids. |
| `drm_match_try` | 538-558 | P+M | Recursive Kuhn augmenting path (21). |
| **`drm_match_crtcs`** | **563-594** | **M+S** | 32 lines: build candidate matrix, keep valid preferences, augment. Blood `drm_assign_crtcs` (`backend/drm/wayland_drm.blood:179-280`) is a *different algorithm* (BFS augmenting) claiming the same result, tested only on its own side. |
| `drm_discover` | 596-658 | P | ioctls + topology preservation policy (~20: old CRTC mapping, usable connector rule, mode table copy, name formatting). |
| **`drm_relayout`** | **662-677** | **M** | 16 lines: gap-free left-to-right x accumulation, max height, fallbacks, writes back to `g_host`. Blood `drm_compact_layout` (`backend/drm/wayland_drm.blood:359-399`) is the richer version of the same policy. |
| `drm_teardown_outputs`, `drm_setup_outputs` | 679-750 | P | GBM/EGL surfaces. |
| `drm_fb_for_bo` | 754-776 | P | FB cache. |
| `drm_commit_output` | 782-808 | P | Atomic property packing. |
| `drm_page_flip_handler`, `drm_fd_dispatch` | 810-831 | P | |
| `drm_restore_outputs` | 835-849 | P | Re-commit after VT switch. |
| `drm_draw_bar` | 853-868 | P+S | Duplicates the bar texture upload from `wayland_render.c:604-614`. |
| **`drm_render`** | **873-934** | **P+M+S** | Per-output scene walk 892-902 duplicates `render_scene` (`wayland_render.c:589-598`); flip scheduling state 880-921 (~20 logic). |
| `drm_pointer_move` | 938-947 | P | Clamp to output. |
| `drm_pointer_button` | 949-963 | P | Uses `x11_button_of` and `x11_mods_of`. |
| `drm_send_modifiers` | 965-972 | P | xkb serialize + send. |
| **`drm_handle_input`** | **974-1082`** | **P+M** | libinput event dispatch: caps/type mapping, touch coordinate mapping, tablet-as-absolute-pointer, axis dropped. Translation policy ~20. |
| `drm_li_dispatch` | 1084-1095 | P | |
| **`drm_card_name`** | **1099-1106** | **M** | 8 lines: `card` + all digits. |
| **`drm_find_and_open_card`** | **1110-1151** | **P+M** | udev enumeration (P) + insertion sort by path (10 pure) + first-open policy. |
| `drm_egl_init` | 1153-1177 | P | EGL. |
| `drm_teardown` | 1186-1204 | P | |
| `wmwl_drm_open` | 1223-1296 | P | Session bring-up. |
| `wmwl_drm_close`, `fd`, `flush`, `poll_event`, `screen` | 1298-1336 | P | |
| `wmwl_drm_outputs` | 1338-1359 | P | ABI record fill from discovered state. |
| `wmwl_drm_take_session_event`, `session_state` | 1361-1374 | P | Queue access. |
| `wmwl_drm_repaint`, `reprobe` | 1376-1399 | P | Reprobe policy (teardown + rediscover) documented as TODO(hw). |
| `wmwl_drm_input_devices` | 1401-1413 | P | Device list marshaling. |
| `wmwl_drm_input_config` | 1415-1429 | P | Store + apply. |
| `wmwl_drm_lid_state` | 1431-1435 | P | Accessor. |
| `wmwl_drm_set_output_enabled` | 1437-1459 | P | CRTC disable/enable + relayout. |

Movable: 10+8+18+4+14+21+32+16+10+20+8+10 = 171; conservative ~135
(excluding some of the ioctl-adjacent parts).

#### `wayland_dmabuf.c` (809)

| Function | Lines | Class | Note |
|---|---|---:|---|
| `dmabuf_probe` | 41-109 | P | EGL format probing. |
| `dmabuf_egl_device`, `dmabuf_node_device` | 114-146 | P | dev_t discovery. |
| **`dmabuf_supported`** | **150-159** | **M** | 10 lines: membership scan over the advertised table. |
| feedback handlers, `feedback_send` | 165-238 | P | Table serialization into memfd. |
| params struct, cleanup | 244-272 | P | fd ownership. |
| `params_add` | 274-297 | P | Plane validation. |
| **`params_create`** | **301-374** | **P+M** | Validation policy: consumed, dimensions, planes, modifiers agree, advertised check (~25). The rest is resource creation. |
| params handlers, impl | 376-392 | P | |
| `dmabuf_destroy_req`, `dmabuf_create_params`, feedback getters | 398-429 | P | |
| `dmabuf_impl`, `dmabuf_bind` | 424-451 | P | Version-dependent format advertisement. |
| `dmabuf_texture` | 457-507 | P | EGLImage import. |
| **`buffer_opaque`** | **511-526** | **M** | 16 lines: kind/solid alpha and DRM/shm format table. No Blood mirror (the draw-mode test covers `buffer_draw_mode`, not opacity). |
| `dmabuf_buffer_cleanup` | 528-542 | P | EGLImage/fd release. |
| sync fd/handle helpers | 548-581 | P | DRM syncobj ioctls. |
| `sync_surface_ready`, `sync_pump` | 583-597 | P | Kernel wait; comment explains why not epoll. |
| `sync_surface_reset` | 599-610 | P | |
| **`sync_surface_commit`** | **612-645** | **P+M** | Double-buffered acquire/release latch + protocol errors (~15). |
| **`sync_surface_presented`** | **647-661** | **P+M** | Signal release, drop handles (~8). |
| timeline/syncobj handlers | 665-780 | P | Resource lifetime. |
| `dmabuf_register`, `syncobj_init`, `syncobj_teardown` | 783-812 | P | Globals + render node. |

Movable: 10 + 25 + 16 + 15 + 8 = ~60 (74 raw).

#### `wayland_desktop_ext.c` (1,115)

| Function | Lines | Class | Note |
|---|---|---:|---|
| `surface_ext_init` | 41-46 | P | Defaults. |
| `surface_release_pending` | 49-71 | P | Buffer release. |
| `surface_ext_free` | 73-96 | P | Teardown. |
| **`pending_timed`** | **98-100** | **M** | 3 lines. |
| **`surface_ext_commit`** | **107-163** | **P+M** | Double-buffered latch: presentation feedback discard by generation, viewport/alpha/content-type/fifo latches, hold decision (~30 policy). |
| **`surface_ext_presented`** | **166-173`** | **P+M** | Clear fifo barrier, release held buffer (8). |
| presentation handlers, `presentation_present` | 179-237 | P | Feedback sends (the seq/refresh bookkeeping is 10 lines policy). |
| viewporter handlers | 243-316 | P | Pending state + validation. |
| single-pixel handler | 334-358 | P | Solid buffer creation. |
| alpha handlers | 371-425 | P | |
| content-type handlers | 431-479 | P | |
| fifo handlers | 485-544 | P | |
| commit-timing handlers, `commit_timer_cb` | 550-609 | P | Timer source. |
| tearing handlers | 615-669 | P | Hint -> global pacing flag (3 lines policy). |
| xdg-output machinery | 675-753 | P | Resource + version-dependent sends (10 lines policy). |
| xdg-dialog handlers | 759-814 | P | Modal hint -> parent property event. |
| **xdg-foreign export/lookup** | **820-844** | **P+M** | Handle generation (`instantwm-%u`) and string lookup (8). Export objects are C state. |
| foreign v1/v2 handlers | 848-1020 | P | Duplicated v1/v2 pairs (same logic twice). |
| toplevel-drag handlers | 1026-1069 | P | Store offsets. |
| binds, `desktop_ext_register` | 1075-1115 | P | |

Movable: ~60.

#### `wayland_toplevel_ext.c` (320)

| Function | Lines | Class | Note |
|---|---|---:|---|
| manager/handle structs, `handle_for` | 18-42 | P | Table scan. |
| `handle_resource_destroy` | 44-49 | P | |
| ext-list handlers | 53-74 | P | |
| wlr handle handlers | 78-160 | P | Each forwards to WM ops (`activate` -> client message, `close` -> `wmwl_close_win`, maximize/fullscreen -> set state). Thin policy. |
| `handle_send_props` | 166-202 | P+S | The `if (initial)` branch at 167-174 has two identical bodies - dead duplication. State array building 175-191 is 10 lines policy. |
| `handle_create` | 204-234 | P | Resource creation + announce. |
| `toplevel_ext_map/unmap/props/state` | 237-271 | P | List walks + sends. |
| manager destroy, binds, register | 277-320 | P | |

Movable: ~15.

#### `wayland_output_ext.c` (374)

| Function | Lines | Class | Note |
|---|---|---:|---|
| `head_send_mode`, `head_send_all`, `output_heads_broadcast` | 50-84 | P | Protocol sends. |
| `mode_resource_destroy`, `config_head_resource_destroy` | 86-100 | P | |
| config head setters | 102-162 | P | Store + validation. |
| **`config_head_apply`** | **165-182** | **M** | Validation (mode size, scale >= 1) and apply policy (~15). |
| **`config_apply`** | **184-198** | **M** | All-or-nothing commit + broadcast (~8). |
| config handlers | 202-257 | P | |
| head/manager handlers, bind, register | 261-374 | P | |

Movable: ~25.

#### `protocols/wayland_protocols.c` (464) - all P

Generated wayland-scanner interface tables (`primary-selection`, `idle-inhibit`,
`idle-notify`, `session-lock`, `screencopy`). "Do not edit by hand." Not logic.

#### `wayland_tests.c` (2,757) - all P

The native test harness: in-process clients exercising the server protocol
(`wmwl_selftest`, clipboard, popup placement, offset buffer, window geometry,
leave-once, layer zones, idle cycle, session lock, spawn client, extra globals,
screencopy, dmabuf, color capture, explicit sync, input protocols,
presentation, viewport, xdg-output, xdg-foreign, data-control,
foreign-toplevel, fifo, output management, output power). Pure helpers such as
`fill_color_quadrants` (1575-1589) and `check_color_quadrants` (1591-1608)
duplicate expectations that also exist in Blood tests, but the harness itself
is native-only by definition: it marshals real protocol objects.

### 4.3 D-Bus host

#### `dbus_host.c` (844) - all P

| Section | Lines | Class | Note |
|---|---:|---|---|
| Header/ownership conventions | 1-42 | P | |
| `BusConn`, `ObjEntry`, counters | 50-75 | P | |
| Message accounting, `dup_n`, `bus_of`, `ensure_threads`, `bus_new`, `bus_remove` | 80-120 | P | |
| Queue (`queue_push`) | 126-139 | P | Bounded 64; overflow policy is in `obj_message`. |
| `obj_message` | 145-172 | P | Vtable dispatch, Peer.Ping, queue or error reply. |
| `conn_filter` | 181-188 | P | Signal fan-in. |
| Connection lifecycle | 194-261 | P | |
| `wmdbus_fd/flush/dispatch` | 263-290 | P | |
| Names and match rules | 296-368 | P | |
| Object registration | 374-410 | P | |
| Queue pop/len | 413-425 | P | |
| Message constructors/accessors | 431-539 | P | |
| `wmdbus_send`, `send_no_reply`, `call_block`, `pending_pop/unref` | 543-600 | P | |
| Read iterators | 606-736 | P | |
| Append iterators | 742-837 | P | |
| Leak counters | 843-844 | P | |

The largest single host with zero movable logic: every function is an
ownership or marshaling wrapper around libdbus.

---

## 5. SUSPICIOUS findings

Ordered by how much damage a drift would do. `C/Blood` means one policy with
two implementations; `C/C` means two copies inside C.

| # | Where | What | Why it matters | Suggested resolution |
|---:|---|---|---|---|
| S1 | `wayland_xwayland.c:633-641` vs `backend/x11/xwayland.blood:81-97` | Launcher focus: C matches a hardcoded list with `strcasestr` (substring, any case); Blood matches a lowercase **prefix**. | `org.gnome.Rofi` or `xdmenu` matches in C but not Blood; `dmenu_ext` matches in C but not Blood. The Blood function is the tested policy and dead. | Emit an override-focus event to Blood and let it decide (uses `override_redirect_takes_focus`), or at minimum align the C matcher to prefix and add a native cross-check over a string grid. |
| S2 | `wayland_xwayland.c:468-487` vs `backend/x11/xwayland.blood:204-230` + `backend/x11/x11_backend.blood:445-453` | `_NET_WM_STATE` client-message decode: C maps only fullscreen/max-vert/max-horz inline, never validates the action, and never handles modal; Blood has the slot table, the modal slot and an action validator. | A client sending MODAL or a garbage action gets different behavior through the XWayland path than through the X11 path. | Cross-check test over atom/action tables; then route through a shared semantic decode. |
| S3 | `wayland_xwayland.c:222-230` vs `backend/x11/xwayland.blood:129-137` | WM_STATE: C writes the property ad hoc; Blood has the ICCCM transition table (`wm_state_step`) and it is dead. | Iconic/withdrawn transitions can drift; XWayland window restoration depends on it. | Native test: map/hide/unmap and compare server `WM_STATE` against the Blood table. |
| S4 | `wayland_xwayland.c:740-897` vs `backend/x11/xwayland.blood:178-200` | Clipboard bridge ownership state machine, implemented twice (the Blood table is dead). | Clipboard loops and stale data are user-visible and hard to debug; the two machines have no shared truth. | Consolidate in `backend/common/selection.blood` (see §7 wave 6) and drive the C side from it. |
| S5 | `wayland_data.c:68-78` vs `backend/wayland/wayland.blood:972-978` | MIME matching semantics differ for a parameterless offer vs a parameterized request. | A client offering `text/plain` may or may not receive `text/plain;charset=utf-8` depending on which side serves it. | Decide the intended rule, align both, add the grid cross-check. |
| S6 | `x11_draw.c:14-49` vs `wayland_bar.c:47-55` | Two UTF-8 decoders: strict (U+FFFD, validates continuation) vs lenient (`'?'`, no validation). | Invalid or truncated text renders differently on X11 and Wayland, and can desync the pen from the bytes consumed. | One shared static helper in a C utility header (they are both C-only raster paths), or align semantics and test both over the same byte corpus. |
| S7 | `x11_draw.c:52-58`, `wayland_bar.c:59-65` | Nerd-Font PUA role table copied twice. | A new icon range must be added in two places (and Rust's bar text). | Same shared helper as S6. |
| S8 | `x11_draw.c:119-133`, `wayland_bar.c:184-197` | Bounded FIFO "no font covers this" cache implemented twice. | Cache policy bugs (e.g. eviction order) would differ per backend. | Shared helper. |
| S9 | `x11_core.c:31-37`, `wayland_core.c:74-80` | `cstr_arg` copied verbatim. | Two FFI marshaling rules to keep in sync. | Shared `host_util.h` (still C). |
| S10 | `wayland_drm.c:563-594` vs `backend/drm/wayland_drm.blood:179-280` | Connector->CRTC assignment: C uses recursive Kuhn's algorithm, Blood uses iterative BFS augmenting. Both claim to port `assign_output_resources`. | Max matching implementations are exactly where subtle bugs live (preference preservation, tie-breaking). The Blood one is tested; the C one is the one that runs on hardware. No equivalence test exists. | Expose a C test hook over the candidate matrix and compare on exhaustive small graphs. Then move the assignment to Blood (REPORT-RAW: C reports connectors/CRTCs, Blood returns the assignment). |
| S11 | `wayland_drm.c:482-495` vs `backend/drm/wayland_drm.blood:96-112` | Best-mode comparator duplicated (preferred, area, refresh). | A drift picks a different mode on hardware. | Same hook/grid approach. |
| S12 | `wayland_desktop.c:700-725` vs `backend/wayland/wayland.blood:625-631` | Layer reserve edge priority duplicated; the C copy is the live one. | A bar on the bottom edge could reserve the wrong edge if either changes. | REPORT-RAW (see §6 #1). |
| S13 | `wayland_desktop.c:355-366` vs `backend/wayland/wayland.blood:885-894` | Session-lock focus selection duplicated; Blood's `lock_keyboard_target`/`lock_focus_allowed` are dead. | A lock-surface change could leak focus to the locked session. | CALLBACK at lock transitions; native lock test extended with the comparison. |
| S14 | `wayland_desktop.c:177-199` vs `backend/wayland/wayland.blood:666-680` | Idle timer decision duplicated; `idle_step`/`idle_remaining` are dead in production. | Idle notifications (screensaver, lock-on-idle) can fire early/late or not at all. | CALLBACK on timer expiry or report elapsed and let Blood decide. |
| S15 | `wayland_extra.c:117-131` vs `backend/wayland/wayland.blood:841-853` | Activation token ring policy duplicated; `activation_step` dead. | Focus-stealing prevention is wrong in one of them. | CALLBACK at token commit/activate (rare). |
| S16 | `wayland_extra.c:552-567` vs `backend/wayland/wayland.blood:864-872` | Text-input stub lifecycle duplicated; `text_input_step` dead. | IME enter/leave mismatch. | CALLBACK at commit (rare) or delete the C branch duplication. |
| S17 | `wayland_window.c:96-124` vs `wayland_xwayland.c:426-439` | Two focus functions: `wmwl_focus` (lock check, toplevel-ext updates) and `focus_surface_set` (no lock check, no toplevel-ext). | X11 windows routed through the second bypass the lock check and the foreign-toplevel state updates. | One function; native target tests already exist (`wayland nested seat delivers input capabilities`, `nested XWayland routes seat input to an X11 client`). |
| S18 | `wayland_xdg.c:421-432` | `ack_configure` compares `serial > s->configure_serial` with wrapping uint32 serials. | After wrap, a valid ack is rejected (client stuck in configure). | Track "last sent" and accept any serial that was sent (or compare with wrap-safe `<=` distance). |
| S19 | `wayland_xdg.c:200-220` | `popup_place` translates the target by `-p->sx`/`-p->sy` but ignores `surface_geo_x/y`, while pointer coordinates elsewhere subtract the geometry origin. | Popups can be misplaced for clients with window geometry (the exact class foot/GTK use). | Compare against the Rust/Smithay behavior; add a native popup test with a parent that sets geometry. |
| S20 | `wayland_surface.c:206-252`, `:370-514` | Buffer attach/commit bookkeeping (`held_prev`, `pending_buffer`, busy flags, bw/bh) has no model and several ownership paths. | Double release, lost release, or wrong size are the classic causes of blinking/stuck clients (cf. STATUS known issues). | Extract a Blood model of the state machine and a native sequence test (attach/commit/hold/release permutations). |
| S21 | `wayland_data.c:766-796` | `selection_transfer` dispatches the event loop while inside a request handler (re-entrancy), with a 2 s deadline. | Any protocol handler can run while the caller's state is mid-update; stuck clients block the WM for 2 s. | Document/guard the re-entrancy (a dispatch-depth flag), or move the wait to a deferred task. |
| S22 | `wayland_toplevel_ext.c:167-174` | `if (initial) { send title; send app-id } else { send title; send app-id }` - both branches identical. | Dead code that suggests a missing distinction (initial vs update). | Delete the branch or restore the intended difference. |
| F1 | `x11_input.c:148-157` | `wm_grab_buttons` lock-variant loop duplicates `backend/x11/x11_backend.blood:1215`; the extern is never called. | Two lock-variant lists; the C one is dead. | Delete the C function (and `wm_ungrab_buttons` if it stays unused). |
| F2 | `wayland_render.c:589-598` vs `wayland_drm.c:892-902` | Scene draw order (layers/toplevels/popups/bars) implemented twice. | One backend can show a different z-order than the other. | Shared C helper for the walk (still C), or a Blood scene list both consume. |
| F3 | `wayland_render.c:604-614` vs `wayland_drm.c:855-867` | Bar texture upload duplicated. | Same. | Shared C helper. |

---

## 6. Ranked MOVABLE items

Scores: R = user-visible bug risk, G = agent-friendliness gain, E = effort
(1 = S, 5 = XL). `score = (R + G) / E`. Mode as defined in §2.

| # | ID | Item | C ref | Lines | R | G | E | Score | Mode | Blood home | Proof test |
|---:|---|---|---|---:|---:|---:|---:|---:|---|---|---|
| 1 | W-RES | Layer reserve edge/amount | `wayland_desktop.c:700-725` | 26 | 4 | 3 | 1 | 7.0 | REPORT-RAW | `backend/wayland/wayland.blood` | native `wayland layer reserves match the host` (margins, negative exclusive, all 16 anchor combos vs `layer_reserve_edge` + amount rule) |
| 2 | X-NWS | XWM `_NET_WM_STATE` decode | `wayland_xwayland.c:468-487` | 20 | 3 | 4 | 1 | 7.0 | CALLBACK / mirror | `backend/x11/xwayland.blood` | native `xwayland net wm state decoding matches the runtime slots` (atoms x actions) |
| 3 | X-LAUNCH | Launcher focus | `wayland_xwayland.c:633-641` | 9 | 3 | 4 | 1 | 7.0 | CALLBACK | `backend/x11/xwayland.blood` | native `xwayland launcher focus matches override_redirect_takes_focus` (string grid) |
| 4 | W-BTN | evdev button table | `wayland_hostwin.c:290-305` | 16 | 3 | 3 | 1 | 6.0 | REPORT-RAW | `backend/wayland/wayland.blood` | native `wayland evdev button table matches the host` (0..0x2ff) |
| 5 | X-NUM | NumLock mask | `x11_input.c:100-115` | 16 | 3 | 3 | 1 | 6.0 | DIRECT | `backend/x11/x11_backend.blood` | native `x11 numlock mask matches the host table` (synthetic modmaps + live map) |
| 6 | W-MIME | MIME offer matching | `wayland_data.c:68-78` | 11 | 3 | 3 | 1 | 6.0 | MIRROR | `backend/wayland/wayland.blood` | native `wayland mime offer matching agrees with mime_matches` (mime grid) |
| 7 | D-BEST | DRM best mode | `wayland_drm.c:482-495` | 14 | 2 | 4 | 1 | 6.0 | REPORT-RAW | `backend/drm/wayland_drm.blood` | native `drm best mode agrees with drm_best_mode` (generated mode lists) |
| 8 | D-LAY | DRM relayout | `wayland_drm.c:662-677` | 16 | 2 | 3 | 1 | 5.0 | REPORT-RAW | `backend/drm/wayland_drm.blood` | native `drm relayout agrees with drm_compact_layout` (enabled masks + widths) |
| 9 | X-DEL | `WM_DELETE` protocol check | `x11_window.c:83-106` | 16 | 3 | 2 | 1 | 5.0 | DIRECT | `backend/x11/x11_backend.blood` | native `x11 wm delete is sent only when advertised` |
| 10 | W-LOCK | Session-lock focus | `wayland_desktop.c:355-366` | 12 | 4 | 4 | 2 | 4.0 | CALLBACK | `backend/wayland/wayland.blood` | native `wayland lock focus policy matches lock_keyboard_target` |
| 11 | W-BUF | Buffer opacity/draw mode | `wayland_dmabuf.c:511-526`, `wayland_render.c:489-494` | 22 | 2 | 2 | 1 | 4.0 | DIRECT | `backend/wayland/wayland.blood` | native `wayland buffer opacity table matches the host` |
| 12 | X-PARSE | XWayland displayfd parse | `wayland_xwayland.c:1054` | 4 | 2 | 2 | 1 | 4.0 | DIRECT | `backend/x11/xwayland.blood` | native `xwayland displayfd parsing agrees with parse_display_number` |
| 13 | W-MODS | xkb -> X11 mods | `wayland_input.c:15-30` | 16 | 4 | 3 | 2 | 3.5 | REPORT-RAW | `backend/wayland/wayland.blood` | native `wayland modifier mask matches the host table` (256 combos) |
| 14 | W-IDLE | Idle timer decision | `wayland_desktop.c:177-199`, `:214-230` | 35 | 3 | 3 | 2 | 3.0 | CALLBACK | `backend/wayland/wayland.blood` | native `wayland idle timers agree with idle_step` |
| 15 | W-TEXTIN | Text-input stub | `wayland_extra.c:552-567` | 16 | 1 | 2 | 1 | 3.0 | CALLBACK | `backend/wayland/wayland.blood` | native `wayland text input stub agrees with text_input_step` |
| 16 | W-SCENE | Scene draw order + bar texture | `wayland_render.c:565-618`, `wayland_drm.c:873-934` | 40 | 3 | 3 | 2 | 3.0 | MIRROR | `backend/wayland/wayland.blood` | native capture test on both backends compared to a Blood scene list |
| 17 | D-CRTC | Connector->CRTC matching | `wayland_drm.c:538-594` | 57 | 3 | 5 | 3 | 2.67 | REPORT-RAW | `backend/drm/wayland_drm.blood` | native `drm crtc matching agrees with drm_assign_crtcs` (exhaustive small graphs) |
| 18 | W-HIT | Scene hit testing | `wayland_core.c:106-154` | 45 | 4 | 4 | 3 | 2.67 | MIRROR / CALLBACK | `backend/wayland/wayland.blood` (new `backend/wayland/wayland_scene.blood`) | native `wayland scene hit testing matches the model` (layout grid) |
| 19 | X-LIFE | XWM managed-window lifecycle | `wayland_xwayland.c:556-714` | ~120 | 5 | 5 | 4 | 2.50 | CALLBACK + ops | `backend/x11/xwayland.blood` | native `xwayland window lifecycle matches the model` (event sequence) |
| 20 | W-COMMIT | wl_surface commit state machine | `wayland_surface.c:370-514` | ~80 | 5 | 5 | 4 | 2.50 | MIRROR (+ callback later) | new `backend/wayland/wayland_commit.blood` | native `wayland commit transitions match the model` (attach/commit/hold permutations) |
| 21 | D-INPUT | DRM input translation | `wayland_drm.c:974-1082` | 20 | 2 | 3 | 2 | 2.5 | MIRROR | `backend/drm/wayland_drm.blood` | native `drm input translation matches the Blood mapping` (needs hw; VM table test) |
| 22 | W-REGION | Region subtraction | `wayland_surface.c:597-620` | 24 | 2 | 3 | 2 | 2.5 | MIRROR | `core/types.blood` | VM property `region subtract is disjoint and preserves area` + native hook |
| 23 | X-CLIP | XWayland clipboard bridge | `wayland_xwayland.c:740-897` + `wayland_data.c:246-335` | ~180 | 4 | 5 | 4 | 2.25 | CALLBACK | new `backend/common/selection.blood` | native `xwayland selection bridge agrees with selection_step` |
| 24 | W-DATA | Selection broadcast/ownership | `wayland_data.c:246-335` | ~70 | 3 | 3 | 3 | 2.0 | CALLBACK | `backend/common/selection.blood` | native `wayland selection ownership matches the model` |
| 25 | W-POPUP | Popup grab tree + place | `wayland_xdg.c:200-296` | ~40 | 3 | 3 | 3 | 2.0 | CALLBACK | `backend/wayland/wayland.blood` | native `wayland popup grab membership matches the model` |
| 26 | W-GEOM | Logical size/scale/geo | `wayland_surface.c:326-350` | 15 | 2 | 2 | 2 | 2.0 | DIRECT | `backend/wayland/wayland.blood` | existing native `wayland host mirrors shm bounds and geometry selection` |
| 27 | W-ACT | Activation token ring | `wayland_extra.c:117-131` | 15 | 2 | 2 | 2 | 2.0 | CALLBACK | `backend/wayland/wayland.blood` | native `wayland activation ring agrees with activation_step` |
| 28 | W-PACE | Present pacing | `wayland_render.c:629-694` | 20 | 2 | 2 | 2 | 2.0 | MIRROR | `backend/wayland/wayland.blood` | native `wayland present pacing agrees with the Blood model` (time table) |
| 29 | W-TEXTIN | Text-input stub | `wayland_extra.c:552-567` | 16 | 1 | 2 | 2 | 1.5 | CALLBACK | `backend/wayland/wayland.blood` | native `wayland text input stub agrees with text_input_step` |
| 30 | W-DND | Drag-and-drop state | `wayland_data.c:432-488` | 40 | 2 | 2 | 3 | 1.33 | CALLBACK | `backend/common/selection.blood` | native `wayland dnd focus transitions match the model` |
| 31 | W-POS | Positioner solver | `wayland_xdg.c:472-612` | 135 | 1 | 1 | 4 | 0.5 | (mirror done) | `backend/wayland/wayland.blood` | existing native `wayland positioner solver matches the host` |

Reading the table: the cheapest high-value work is **not** the biggest state
machine; it is the group of one-day table moves (W-RES, X-NWS, X-LAUNCH,
W-BTN, X-NUM, W-MIME). The large state machines (X-LIFE, W-COMMIT, X-CLIP)
stay in C for now but should get Blood models in the same waves so later moves
are cheap.

---

## 7. Extraction waves

Waves are ordered to avoid file conflicts: X11 first (no Wayland owner
touches those files), then the Wayland pure-mirror files, then DRM, then
XWayland, then the shared Wayland state-machine files, then the selection
files. `wayland_tests.c` and `backend/wayland/wayland_tests.blood` are shared by several waves
and must be edited only inside the owning wave.

**Global gate for every wave** (run from `instantwm/`, per AGENTS.md):

```sh
blood check
blood test --engine vm
xvfb-run -a -s "-screen 0 1280x800x24" blood test --release --engine native
```

Baselines today: 259 VM tests, 285 native tests (STATUS.md:78). A wave must not
reduce either count, and its new cross-check test must fail if the C or Blood
side is perturbed (mutation check: flip one table entry, see red).

### Wave 1 - X11 host quick wins

- **Files**: `x11_input.c`, `x11_window.c`, `x11_randr.c`,
  `backend/x11/x11_backend.blood`, `backend/x11/x11_backend_tests.blood` (native).
- **Items**: X-NUM, X-DEL, D-BEST-style RandR pieces (`mode_refresh_milli`,
  free-CRTC offer, CRTC extent), delete `wm_grab_buttons`/`wm_ungrab_buttons`
  if unused.
- **Mechanism**: DIRECT. `get_modifier_mapping` and `keysym_from_code` are
  already exposed; `get_property32` + `send_client_message_slice` cover
  WM_DELETE; Blood already computes the CRTC requests.
- **Blood gain**: ~80 lines.
- **Gate**: global gate + native `x11 numlock mask matches the host table`
  (new), `x11 wm delete is sent only when advertised` (new), existing
  `x11 backend randr apply roundtrip under Xvfb` and
  `x11 backend native host roundtrip`.

### Wave 2 - Wayland pure reports

- **Files**: `wayland_desktop.c`, `wayland_hostwin.c`, `wayland_extra.c`,
  `wayland_dmabuf.c`, `wayland_render.c`, `backend/wayland/wayland.blood`,
  `backend/wayland/wayland_tests.blood` (native).
- **Items**: W-RES, W-BTN, W-BUF, W-SCALE (fractional), idle decision (first
  half of W-IDLE), delete the dead C copies of cursor tables when the
  callback lands.
- **Mechanism**: REPORT-RAW (`layer_infos` instead of `exclusive_reserves`;
  `WmwlEvent.code` carries evdev for pointer buttons; opacity/draw mode
  computed in Blood from `(kind, format, solid)`), CALLBACK for idle.
- **Blood gain**: ~110 lines.
- **Gate**: global gate + native `wayland layer reserves match the host`,
  `wayland evdev button table matches the host`,
  `wayland buffer opacity table matches the host`,
  `wayland idle timers agree with idle_step`.

### Wave 3 - DRM pure policy

- **Files**: `wayland_drm.c`, `backend/drm/wayland_drm.blood`, `backend/drm/wayland_drm_tests.blood`
  (VM for pure; native for hooks).
- **Items**: D-CRTC, D-BEST, D-LAY, lid aggregation, connector type/name
  tables, card-name parse + insertion sort.
- **Mechanism**: REPORT-RAW for the matching: `wmwl_drm_open` reports
  connectors (possible-CRTC bitmask), CRTCs and preferred assignments as a
  table; Blood returns the assignment through an op (or the host validates
  the Blood assignment when the session starts). Mode selection: C reports
  the mode table, Blood picks the index.
- **Blood gain**: ~95 lines.
- **Gate**: global gate + native
  `drm crtc matching agrees with drm_assign_crtcs` (exhaustive graphs up to
  4 heads x 4 CRTCs), `drm best mode agrees with drm_best_mode`,
  `drm relayout agrees with drm_compact_layout`; VM model test for the
  session state machine (`DrmSessionState.step` already exists in
  `backend/drm/wayland_drm_tests.blood`).

### Wave 4 - XWayland policy (classification/state/decode/display)

- **Files**: `wayland_xwayland.c`, `backend/x11/xwayland.blood`,
  `backend/x11/xwayland_tests.blood` (native).
- **Items**: X-LAUNCH, X-NWS, S3 WM_STATE, X-PARSE displayfd, `xwl_read_props`
  flag assembly where it duplicates Blood semantics.
- **Mechanism**: CALLBACK for launcher focus (C emits an override-focus
  request event; Blood decides and applies existing focus effects) and for
  NET_WM_STATE (C emits the raw atom pair with a small semantic enum; Blood
  applies `xwl_net_wm_state_apply`). DIRECT for displayfd parsing.
- **Blood gain**: ~100 lines.
- **Gate**: global gate + native
  `xwayland launcher focus matches override_redirect_takes_focus`,
  `xwayland net wm state decoding matches the runtime slots`,
  `xwayland displayfd parsing agrees with parse_display_number`, and the
  existing `nested XWayland adopts an X11 client`.

### Wave 5 - Wayland scene, focus and commit

- **Files**: `wayland_core.c`, `wayland_surface.c`, `wayland_input.c`,
  `wayland_desktop.c`, `wayland_xdg.c`, `backend/wayland/wayland.blood`,
  new `backend/wayland/wayland_scene.blood` and `backend/wayland/wayland_commit.blood`,
  `backend/wayland/wayland_tests.blood` (native).
- **Items**: W-HIT, W-LOCK (second half of W-LOCK), W-MODS, W-POPUP, W-COMMIT.
- **Mechanism**: MIRROR for hit testing and commit (hot paths) with a C
  snapshot hook; CALLBACK for lock focus and popup grabs (rare).
- **Blood gain**: ~140 lines.
- **Gate**: global gate + native
  `wayland scene hit testing matches the model`,
  `wayland commit transitions match the model`,
  `wayland lock focus policy matches lock_keyboard_target`,
  `wayland modifier mask matches the host table`, and the existing
  `wayland session lock takes and releases the session`,
  `wayland focus leave is sent once with a real surface`.
- **Property/model tests**: `backend/wayland/wayland_tests.blood` model tests (VM
  where the Blood function is pure) plus `verify_tests.blood` only if the
  extraction touches layout-adjacent rect algebra.

### Wave 6 - Selection, clipboard and DnD

- **Files**: `wayland_data.c`, `wayland_xwayland.c` (clipboard section only -
  starts after wave 4), new `backend/common/selection.blood`,
  `backend/x11/xwayland_tests.blood` (native).
- **Items**: X-CLIP, W-DATA, W-DND, W-MIME alignment.
- **Mechanism**: CALLBACK at owner changes (rare) + one merged state machine
  for clipboard ownership; `wm_selection_clear/write` stay C as data holders.
- **Blood gain**: ~120 lines.
- **Gate**: global gate + native
  `xwayland selection bridge agrees with selection_step`,
  `wayland selection ownership matches the model`,
  `wayland dnd focus transitions match the model`, and the existing
  `nested XWayland clipboard bridges both directions`,
  `wayland clipboard roundtrip between two clients`.

**Total first-pass gain**: ~645 Blood lines, ~500-600 C lines deleted
(the remainder of the 2,228 movable is in waves 7+ after ownership refactors,
or deliberately stays C as a tested mirror).

---

## 8. What must stay in C (and why)

- **Resource lifetimes and fds**: every `*_resource_destroy`, pool refcount,
  buffer busy/release, seat/pointer/keyboard resource list, Xwayland process
  and socketpair handling, DRM fds/GBM/EGL surfaces, libdbus message/iterator
  ownership. Blood cannot own libwayland/libxcb/libdbus/libdrm objects.
- **Protocol dispatch tables**: every `*_impl` vtable, bind functions,
  generated `protocols/wayland_protocols.c`, and the xcb event switch in
  `x11_core.c:192-487`.
- **GL/EGL/Xft/FreeType/XRender call sites**: shaders and texture upload,
  font faces and glyph rasterization, XImage channel math. The arithmetic
  around them is noted as movable only where it is a policy table
  (buffer opacity), not where it is per-pixel buffer work.
- **Hot-path predicates**: region clamp, hit test, draw order. Keep C, keep a
  Blood model, cross-check natively - a callback per motion/frame would trade
  a few lines for a performance and re-entrancy risk.
- **The event queue** (`push_event`/`pop_event`, `WM_EVENT_CAP`): C produces
  events from protocol dispatch; Blood consumes them. Moving the ring would
  need the producers to call Blood, which is the wrong direction.
- **`wayland_tests.c`**: native test harness; it only shrinks when the C hook
  it tests is deleted.

---

## 9. Dependencies and open questions

1. **Callback ABI**: `services/dbus.blood:210-212` proves `std.ffi.CFn<fn(u64, u64) -> i32>`
   works. Every CALLBACK item assumes that pattern can be instantiated per
   extern service (one callback slot in host state). Confirm cost and
   lifetime rules (Blood function must outlive the host call) before wave 2.
2. **String crossings**: launcher matching and MIME matching need strings in
   the callback. Either pack `(ptr, len)` into a u64 pair or keep the decision
   in C with a cross-checked table (MIRROR). Wave 4 assumes the event carries
   a pre-interned semantic code, not a string.
3. **Atom namespaces**: the XWM connection and the WM's X11 connection have
   separate atom ids for the same names. Any "shared decode" between
   `backend/x11/x11_backend.blood` and `backend/x11/xwayland.blood` must compare
   semantic slots, never raw atom ids.
4. **Hardware**: all DRM items are verifiable only as pure functions today
   (`TODO(hw)` in `wayland_drm.c:29-45`, docs/architecture/PARITY.md:44-48). Moving the matching
   into Blood makes it *more* testable, not less.
5. **File owners**: waves 1-4 touch disjoint file sets. Wave 5 and 6 both touch
   `wayland_desktop.c`/`wayland_data.c`; run them sequentially. `wayland_host.c`
   is gone - it was split - so any doc still naming it (README.md:47,
   STATUS.md:53, docs/architecture/PARITY.md:8) should be updated in a docs-only change.
6. **Baseline drift**: the native suite depends on Xvfb, GL drivers and
   installed fonts; tests that need a parent compositor skip under Xvfb. The
   285 baseline is a snapshot; record the exact skip list before each wave.
