# Adversarial X11 client robustness wave (branches `wt/advx` + `wt/advx2`)

Initial wave branch `wt/advx` (base `98edcdb`, Blood 0.0.22). Follow-up
hardening wave branch `wt/advx2` (base `5e6e2b5`, Blood 0.0.22). Worktrees
`/home/benjamin/stuff/.worktrees/advx` and
`/home/benjamin/stuff/.worktrees/advx2`; every Blood command used
`--db /home/benjamin/stuff/instantWM-blood/.blood` and
`TMPDIR=/home/benjamin/stuff/.tmp`. Scratch artifacts/logs are under
`/home/benjamin/stuff/.tmp/advx-*` and `/home/benjamin/stuff/.tmp/advx2-*`.
The main `/home/benjamin/stuff/instantWM-blood` working tree was not modified.

## 1. Client harness and tests

- `testclients/adv_x11.c` — reusable, dependency-light Xlib/Xext
  client (`gcc -std=c11 -O2 adv_x11.c -o adv_x11 -lX11 -lXext`). It writes
  unbuffered `WIN <id> <role>`, `READY`, `FOCUS_*`, `MAP`, `CONFIGURE`,
  `WM_PROTOCOL ...`, `GRAB/KGRAB`, `DONE`, `SKIPPED` lines to `--report PATH`
  so tests synchronize deterministically.
  Modes: `window` (generic flags: `--override`, `--input-only`, `--raw-hints`,
  `--hints-format`, `--state`, `--urgent`, `--never-focus`, `--take-focus`,
  `--no-protocols`, `--no-delete`, `--transient`, `--modal`, `--dialog-type`,
  `--argb`, `--shape`, `--borderless`, `--steal-focus`, `--title-len`,
  `--self-resize`, `--self-unmap-after`, etc.), `dialog` (parent +
  transient/modal child), `multi N` (with `--drop-first-after`,
  `--last-configure`), `mapstorm N`, `destroystorm N`, `destroyrace N`,
  `popupstorm N`, `grab pointer|keyboard|confine`, `propschurn N`,
  `confstorm N`, `selftile`, `closecheck`, `badmessages`.
- `scripts/adversarial/README.md` — build/run notes for the harness.
- `instantwm/backend/x11/adversarial_x11_tests.blood` — 17 regression tests (2 VM,
  15 native under Xvfb): the original 11 (1 VM + 10 native) plus the
  `wt/advx2` follow-up `sane_floating_spawn_rect` pure test and 5 native tests
  (130-window tracking, 34-window hide/destroy pending-unmap storm, close
  graceful escalation, floating spawn sanity, 100-window incremental EWMH).
  Native tests compile `adv_x11.c` into a `TempDir` and spawn real clients
  against `X11Backend`. Every scenario checks
  `Model.invariant_violations(model).is_empty()`, X focus == model selection ==
  `_NET_ACTIVE_WINDOW`, `_NET_CLIENT_LIST` == managed client set, actual X
  geometry/border == model for every visible client (fullscreen: monitor rect;
  hidden clients are unmapped and parked offscreen by visibility), then proves
  responsiveness with a following client or event where applicable. Additional
  pure unit coverage for the new helpers (`position_explicit_at`,
  close-policy matrix, `EwmhWriteCache`, expanded `ManagedWins`/`PendingUnmaps`
  sets) lives in `instantwm/backend/x11/x11_backend_tests.blood`.
- Live verification additionally ran the real release WM under fresh
  Xvfb 1280x800x24 sessions (window geometry/stacking via `xwininfo`/`xprop`,
  RSS/fd checks in `/proc`).

## 2. Case coverage

Legend: **PASS** (handled correctly, regression test), **FIXED** (was broken,
fixed here with a failing-before observation + test), **OPEN** (documented
pending change in a file reserved by another agent), **UX-QUESTION** (not
encoded in tests; needs a user/product decision).

| Adversarial case | Status | Evidence / note |
|---|---|---|
| Override-redirect popups/tooltips/menus, borderless windows | **PASS** | `popupstorm` maps/unmaps/calls `XSetInputFocus` repeatedly; stays unmanaged, border 0, never steals focus from selected managed client (`x11 override-redirect input-only and focus steals`). Motif no-decor `--borderless` client gets `is_borderless` and X border 0 (`absurd hints ... borderless`). |
| Input-only windows | **FIXED** | Before: C host delivered `MapRequest`, runtime adopted/tiled the InputOnly window, gave it a slot, border and focus (live: `Class: InputOnly`, `WM_STATE Normal`, 1280x767). Fix: `x11_core.c` `wm_poll_event` checks class on `MapRequest` and maps InputOnly windows directly without emitting `MapRequest` (`x11_core.c:357-374`). Test asserts mapped, class 2, border 0, no `WM_STATE`/`_NET_WM_DESKTOP`, no focus. |
| 1x1 / zero-size windows | **PASS** | 1x1 client is managed and tiled into a positive slot; zero-size configures are rejected by the server before redirect (1x1 is the minimum valid window). Included in `absurd hints ...` test. |
| min/max/aspect/size-increment hints | **PASS (aspect landed on `wt/hints`)** | `WM_NORMAL_HINTS` min/max/increment/base and `PAspect` words 11-14 are parsed; tiled fill ignores hints for slot size, floating snap clamps; inverted/absurd/negative hints bounded. `PAspect` min/max adoption and aspect-constrained interactive resize landed on `wt/hints` (merged onto master with this wave) and `runtime/client_messages.blood` refreshes aspect fields live. The adversarial test covers extreme min/max/inc and an aspect-only client staying bounded. |
| Huge/absurd geometry hints | **FIXED** | Before: legal `WM_NORMAL_HINTS` min/max/base/inc = `INT32_MAX` (or negative base) trapped `integer_overflow` in `min_slot_size_gated` (`layout/arrange.blood:67`) and killed the WM (`blood trap ...` live). Fix: saturating slot minimum and clamped hint fields before `SizeHints.constrain` in `layout/arrange.blood:60-160`; VM test `adversarial absurd size hints never overflow layout arithmetic` + native `absurd hints...` test. |
| Negative positions | **FIXED (floating spawn)** | Tiled client spawned at `-500,-400` is laid out inside the work area. Explicitly positioned/fixed *floating* client at `-600,-400` is now centered/clamped into the work area (`sane_floating_spawn_rect`, `wm/manage.blood`), automatic floating backends center over parent/work area, explicit USPosition/PPosition partially visible positions clamp, and oversized positions anchor; `WindowProps.position_explicit` parses `WM_NORMAL_HINTS` USPosition/PPosition (Wayland default false). Native `adversarial x11 floating spawn position sanity` (raw-hints negative/offscreen fixed client + auto dialog + partial explicit) and pure `adversarial sane floating spawn...`. |
| Transient-for dialogs and modal windows | **PASS** | `dialog --modal` test: parent tiled, child floating with `transient_for == Some(parent)` and `is_modal`, focus on modal child; unmapping returns focus to parent. Non-modal transient child floats, focuses, returns focus on unmap. |
| Clients without `WM_CLASS`/`WM_NAME` | **PASS robustness / UX-QUESTION** | Clients map, manage, paint (bar paint exercised with empty titles), invariant checks pass. Placeholder differs from Rust (`BROKEN = "broken"` vs empty strings); flagged as UX/parity question, not encoded in tests. |
| Pre-map `_NET_WM_STATE` fullscreen | **FIXED** | Before: pre-map fullscreen client ended at work-area rect `0,33 1280x767` with bar visible (live `xwininfo`), because `animated_visibility_plan` republished underlying `c.geo` after the fullscreen `Configure`. Fix in `runtime/animation.blood:877-913`: visible true-fullscreen entries use the monitor rect unless overview is active; live now `0,0 1280x800` border 0 with bar logically suppressed; native tests. |
| Pre-map `_NET_WM_STATE` maximized | **PASS** | Real client with `_NET_WM_STATE_MAXIMIZED_{VERT,HORZ}` before map in floating lens enters `Maximized`, fills work rect, atoms advertised, invariants pass. |
| Pre-map `_NET_WM_STATE` above/below | **PASS safe / UX-QUESTION** | Clients are adopted and tracked normally, property preserved; stacking policy ignores above/below. Checked Rust: native X11 `properties.rs::update_window_type` handles only modal/fullscreen/maximized and `startup.rs` does not intern ABOVE/BELOW, so Rust native X11 parity is to ignore them (Rust Wayland's XWayland policy has an `is_above` path, Blood's `Client.keep_above` z-layer hook exists but is unpopulated on X11). No invented semantics; needs a product decision if above/below should map to keep_above/keep_below. |
| Urgency hints | **PASS** | Urgent + never-focus client retains `is_urgent` and `WM_HINTS` urgency bit while never focused; focus clears urgency via existing path. Test also checks no focus steal. |
| Clients without `WM_DELETE_WINDOW` | **FIXED** | Ported Rust `kill.rs` policy: `CloseGraceful` reads `WM_PROTOCOLS`; with `WM_DELETE_WINDOW` sends the delete message; with a complete known protocol list lacking it escalates to `XcbHost.kill` under a server grab; with missing/unreadable/truncated protocols it stays a safe no-op (never kills blindly). Native `adversarial x11 close graceful escalates only for known delete-less protocols` uses `closecheck --no-protocols` (stays managed), `--take-focus --no-delete` (killed/unmanaged), and normal delete; pure policy-matrix test + updated native owned-window test. |
| `WM_TAKE_FOCUS` clients | **PASS** | Real client advertises protocol, receives `WM_TAKE_FOCUS` ClientMessage on focus (report log) and holds X focus; close/delete protocol handling checked. |
| Multiple top levels in one process / same `WM_CLASS` | **PASS** | `multi 4` creates 4 top levels in one process; after client destroys the first, remaining 3 stay managed/focused/tracked, same class, invariants pass. |
| 129+ managed top-level windows | **FIXED** | `ManagedWins` cap raised 128 -> 1024 with one-shot capacity warning; native `adversarial x11 tracks more than 128 managed windows` maps `multi 130 --last-configure`; the 130th client's ConfigureRequest (3,7 999x777) is re-asserted to its tiled slot instead of granted verbatim. |
| ARGB / shape clients | **PASS** | 32-bit ARGB visual client (when Xvfb offers one; otherwise client reports `SKIP argb`) and XShape half-shaped client are managed/bounded/geometry-matched. |
| Pointer / keyboard grabs and confined pointer | **PASS** | Real clients grab pointer/keyboard/confined pointer; WM still maps/focuses a new client, pointer keeps arriving to grabbing client, pointer confinement respected, killing grab client releases grab/unmanages its window and focus stays consistent. |
| Clients resize themselves while tiled / ignore ConfigureNotify / configure storms | **PASS** | `selftile` requests 900x650 on ConfigureNotify (bounded 6 times, stays exact slot, exits cleanly); `confstorm 40` random geometry/border requests never move/shrink/upsize tiled client past slot; invariants/geometry checked while alive. |
| Map/unmap/withdraw storms and destroy-while-managed races | **FIXED pending-unmap bookkeeping** | `mapstorm 20` remains one managed client; `destroystorm 16` ephemerals all removed, survivor managed/selected; `destroyrace 40` map+destroy-before-handle leaves model count unchanged; next client maps/focuses. `PendingUnmaps` cap raised 32 -> 256, entries retire after the second suppressed UnmapNotify, and DestroyNotify/withdrawal/map remove stale ids; native `adversarial x11 hide destroy storm beyond 32 pending unmaps` hides 34 windows, destroys them, then verifies a fresh client's self-withdraw is delivered and EWMH props written. |
| Property churn, malformed properties, stale properties | **PASS safe** | `propschurn 15` mutates bad UTF-8 title/class, state/hints, deletes title/class; `badmessages` sends bogus `_NET_WM_STATE` actions/unknown atoms/`_NET_CURRENT_DESKTOP`/`_NET_WM_DESKTOP`/`_NET_WM_MOVERESIZE`/tray opcodes plus self-transient modal mutation. Client stays tracked, valid UTF-8 strings, geometry/invariants consistent. Deletion keeps stale title (Rust filters empty titles too — parity; UX question). |
| Malformed event / error / property-notify bursts | **FIXED** | See §3.2/§3.3; host pump skips dropped events and WM-owned mirror echoes; direct host test verifies `ConfigureNotify`, async `XError`, non-owned `MapNotify`, root `_NET_CLIENT_LIST` echo are skipped while sentinel `WM_NAME` PropertyNotify and own `MapNotify` still arrive. |
| WM responsiveness / leaks | **FIXED EWMH property amplification** | Storm group live RSS 17,464 → 17,692 KiB, fds 8 → 8, still handled ping client after 40-cycle storms; every native test ends with responsiveness/invariant checks. `sync_ewmh` now caches root property groups and per-client `_NET_CLIENT_INFO`/`_NET_WM_DESKTOP` (invalidated on destroy/withdraw/map), and native `adversarial x11 hundred window EWMH sync stays incremental` maps 100 real windows in 2698 ms, then a one-client desktop/tag change costs 2 round trips instead of the baseline 208 (steady snapshot 0). Cache pure tests in `backend/x11/x11_backend_tests.blood`. |

## 3. Bugs found and fixed

### 3.1 InputOnly top-level windows were adopted as tiled clients

Live before: an InputOnly window mapped with class `InputOnly`, was resized
to the full tile (1280x767+0+33), received `WM_STATE(Normal)`, became selected
and received keyboard focus. The WM cannot draw or decorate it and it
consumes a layout slot.

Fix (`x11_core.c:357-374`): on `XCB_MAP_REQUEST`, query attributes; if
`_class == XCB_WINDOW_CLASS_INPUT_ONLY`, issue `MapWindow` directly (so the
client is not left unmapped/stalled), flush, and do not emit `MapRequest`.
If attributes fail (window destroyed in the race) drop the event. Regression:
native `adversarial x11 override-redirect input-only and focus steals stay
unmanaged`.

### 3.2 Dropped raw events made the event pump stall for a poll timeout each

`backend/x11/x11_backend.blood` `next_event` calls `XcbHost.poll_event` and then
`translate_wm_event`; event kinds with no `BackendEvent` translation
(`ConfigureNotify`, `CreateNotify`, `ReparentNotify`, selection events,
errors, non-WM-owned `MapNotify`) made `next_event` return `None`. Because
`xcb_poll_for_event` has already drained the socket into libxcb's user queue,
the runtime's drain loop stops and `Poll.wait` sleeps for a full timeout
(16 ms while animating, 50 ms idle) before consuming the next queued event.

Measured live before fix (spawn client during spawn animation):

- first window mapped at 13 ms;
- second window mapped at **386.8 ms**;
- dialog spawn → parent mapped **2211 ms**, child mapped **3655 ms** (≈3.6 s).

Fix (`x11_core.c:223-277, 371-495`): `wm_poll_event` skips drop-only kinds
itself (errors, `ConfigureNotify`, `ReparentNotify`, `CreateNotify`,
selection events), skips `MapNotify` for non-WM-owned windows, and keeps
`MapNotify` for WM-owned windows so existing host/smoke diagnostics still
pass. After fix: second window maps at **15.3 ms**, dialog child at
**175.3 ms** (~20 ms after its map at 154 ms).

Regression: native `adversarial x11 host skips dropped events without
starving later events` (checks `ConfigureNotify`, async error, non-owned
`MapNotify`, root mirror PropertyNotify are skipped; sentinel `WM_NAME`
PropertyNotify and own `MapNotify` are still delivered).

### 3.3 EWMH mirror property feedback and synchronous property writes

`x11_write_ewmh` writes root EWMH properties plus `_NET_CLIENT_INFO` and
`_NET_WM_DESKTOP` for **every** client on every snapshot change; the WM's
root/client masks include `PropertyChange`, so it reads its own mirror writes
back as property changes. Each notification ran `read_props` (a batch of
synchronous property round trips) and another snapshot build. With 60+
top-level windows this became an O(N²) amplification; the live WM stayed at
~85 % CPU and did not handle a ping client for >2.5 s (at 140 windows it was
still ~85 % CPU / stale `_NET_CLIENT_LIST` after 15 s).

Fix (`x11_core.c:236-266, 406-421`): skip PropertyNotify echoes for
WM-owned mirror properties — root `_NET_CLIENT_LIST`, `_NET_ACTIVE_WINDOW`,
`_NET_NUMBER_OF_DESKTOPS`, `_NET_CURRENT_DESKTOP`, `_NET_DESKTOP_NAMES`,
`_NET_DESKTOP_VIEWPORT`, `_NET_DESKTOP_GEOMETRY`, `_NET_WORKAREA`, and
client `_NET_WM_DESKTOP`, `_NET_CLIENT_INFO`, `WM_STATE`. These properties
are WM-owned; runtime client refresh does not derive state from them
(desktop/client-info/state are read at map only; root property events are
ignored by `event_property`). Client-owned properties (title, class, hints,
protocols, `_NET_WM_STATE`, ...) are still delivered.

After fix live: 60 windows plus ping maps promptly with idle CPU after
settling (probe: ping handled ~0.1 s after spawn); 100/140 windows still take
several seconds to settle because per-map layout + spawn animation + bar
repaint are O(N²) (see residual OPEN below), but the WM always recovers,
handles the next client and never loses clients.

Regression: direct root mirror-echo skip assertion in the host pump test;
all multi-window native tests rely on the deduplicated event path.

### 3.4 Absurd ICCCM size hints crashed the layout arithmetic

A real client with `WM_NORMAL_HINTS` min/max/base/increment = `INT32_MAX`
crashed the live WM:

```
blood trap: integer_overflow in instantwm:instantwm.min_slot_size_gated at
instantwm/layout/arrange.blood:67
```

Fix (`layout/arrange.blood:60-160`): `min_slot_size_gated` uses
`sat_add_i32` for border/gap/bar-floor sums; `hinted_size` clamps every hint
field to `0..65535` before `SizeHints.constrain` (negative base/min/inc and
INT32_MAX fields were also overflowable in the subtract/add arithmetic).
Regression: VM `adversarial absurd size hints never overflow layout
arithmetic` (both slot minimum and snap-constrain paths) and native
`adversarial x11 absurd hints tiny bare bad-title borderless clients stay
bounded`.

### 3.5 Pre-map `_NET_WM_STATE_FULLSCREEN` was reverted to the work area

Before fix, a real client setting `_NET_WM_STATE_FULLSCREEN` before mapping
entered `ClientMode.RealFullscreen` and advertised the atom, but the runtime
visibility transaction (`animated_visibility_plan`) republished its
underlying `c.geo` (the normal tile slot), so live `xwininfo` showed
`1280x767+0+33` instead of `1280x800+0+0` with the bar visible. `manage_client`
(and the pre-map `net_wm_state` add path) deliberately keeps the underlying
restore geo; fullscreen presentation lives in arrange's `fullscreen_moves`.

Fix (`runtime/animation.blood:877-913`): when building the visibility plan,
visible true-fullscreen clients get their owning monitor's full rect (unless
overview is active); in-flight animation frames still take precedence. Live
after fix: `0,0 1280x800 border 0`, bar suppressed; existing fullscreen
message test still passes and native pre-map fullscreen test asserts full
monitor geometry + focus invariants.

## 4. Follow-up wave (`wt/advx2`) fixes and remaining items

The follow-up wave owned `backend/x11/x11_backend.blood`,
`backend/x11/x11_backend_tests.blood`, `backend/x11/x11.blood`, `x11_*.c/h`,
`backend/x11/x11_tests.blood`, `wm/manage.blood`, `layout/arrange.blood`, tests,
`testclients/adv_x11.c`, and docs. `core/types.blood` item 1 was owned
separately and was not touched. Every fix below has a regression test and a
temporary behavior-disable failing-before observation (sources restored).

### Fixed in `wt/advx2`

1. **`ManagedWins` cap 128** — **FIXED.**
   `ManagedWins` is now bounded at `MANAGED_WIN_CAP = 1024` (Copy cell state)
   with a one-shot `warned` flag routed through new `WARN_SLOT_MANAGED_CAP`
   (`x11_core.c` warns once). The 129th+ managed window is tracked, so its
   ConfigureRequest is re-asserted to its tile slot instead of granted
   verbatim, and destroy/unmap bookkeeping works. Native regression
   `adversarial x11 tracks more than 128 managed windows` (`multi 130
   --last-configure`: last client asks for 3,7 999x777 and ends at its tiled
   geometry). Failing-before: temporary cap 128 failed the native test at
   `assert !(g.w == 999 && g.h == 777)` (warning emitted, 130th window moved
   itself). Pure set/overflow test in `backend/x11/x11_backend_tests.blood`.

2. **`PendingUnmaps` cap/stale entries** — **FIXED.**
   `PendingUnmaps` capacity is now `PENDING_UNMAP_CAP = 256`; each entry
   records `PENDING_UNMAP_NOTIFICATIONS = 2` and `note_suppressed` retires it
   after the second swallowed UnmapNotify (window + root copies). DestroyNotify,
   client withdrawal, `MapWin` and `KillWin` remove the entry; at capacity the
   oldest entry is evicted so the newest unmap is still covered.
   Native regression `adversarial x11 hide destroy storm beyond 32 pending
   unmaps`: 34 managed windows are WM-hidden, their client is killed to deliver
   DestroyNotify for all, then a fresh client maps and self-unmaps (real
   non-synthetic UnmapNotify); it must be unmanaged, not swallowed by a
   stale pending id, and its EWMH properties are written. Failing-before:
   temporary `PENDING_UNMAP_CAP = 32` failed the pure storm test (`32 != 40`).
   Temporarily disabling the DestroyNotify pending-unmap cleanup did not
   reproduce a window-id collision in one native run (the X server assigned a
   different id to the next connection), so stale-id delivery is verified by
   the explicit remove/note_suppressed pure tests and the cleanup path in
   `next_event`; the native storm test exercises the full 34-window path and
   a post-storm client self-withdraw.

3. **`CloseGraceful` XKillClient fallback** — **FIXED.**
   Ported Rust `backend/x11/kill.rs`: `CloseGraceful` reads `WM_PROTOCOLS`
   with `get_property32`; if `WM_DELETE_WINDOW` is listed it sends the delete
   ClientMessage; if a complete known list (1..=16 atoms) lacks it, it calls
   `XcbHost.kill` under `grab_server`/`ungrab_server`; missing (count 0),
   unreadable or truncated lists stay a safe no-op (never kill blindly).
   Pure `protocols_known`/`should_xkill_client`/`close_graceful_action` matrix
   tests and native `adversarial x11 close graceful escalates only for known
   delete-less protocols` (`closecheck --no-protocols` stays managed,
   `--take-focus --no-delete` is killed/unmanaged, advertised delete receives
   `WM_DELETE_WINDOW`). The native owned-window test was updated to cover
   delete, kill fallback and missing protocols. Failing-before: temporary
   no-op kill arm failed the native test after 3 managed remained instead of 2.

4. **Floating spawn position sanity** — **FIXED.**
   Ported Rust `sane_floating_spawn_rect` to `wm/manage.blood`:
   `position_explicit` is parsed from `WM_NORMAL_HINTS` USPosition/PPosition
   (`position_explicit_at`, default false on Wayland), rule FloatCenter /
   scratchpad clear it, FloatFullscreen / valid geometry rules preserve it;
   automatic floating spawns center over the transient parent or work area;
   explicit positions are kept when usable, clamp partially visible positions
   fully into the work area, center fully-offscreen axes and anchor oversized
   axes to the work-area start. On change the rect is recorded through
   `Client.update_geometry` and `Client.save_floating_geometry` (normal
   floating, snap None) so `resolve_float_rect` rebases it correctly later;
   size/hints are preserved. Native regression `adversarial x11 floating
   spawn position sanity` (raw-hints USPosition fixed client at `-600,-400`
   centered to 487,312, automatic dialog centered, partial explicit clamped
   under bar) and pure `adversarial sane floating spawn centers automatic and
   clamps explicit` (also parent centering, oversized anchor, saved_float
   resolve). Failing-before: temporary disabled helper failed the native test
   at `-600 != 487`.

5. **100+ window EWMH property feedback** — **FIXED (property writes).**
   `sync_ewmh` now calls `x11_write_ewmh_cached`: root desktop metadata,
   workarea and client-list writes are hash-cached separately; active window
   is compared; each client's `_NET_CLIENT_INFO` and `_NET_WM_DESKTOP` is
   written only when its tags/monitor/desktop changed (bounded 256-entry
   cache; overflow clients rewrite safely). Entries are removed and the full
   snapshot hash invalidated on DestroyNotify, withdrawal, `MapWin` and
   `KillWin`, and state changes are detected by field comparison. Public
   EWMH behavior is unchanged. Native regression `adversarial x11 hundred
   window EWMH sync stays incremental`: 100 real windows map in 2698 ms
   (within a generous 20 s budget), unchanged snapshot costs 0 round trips,
   and changing one client's desktop/tag then restoring costs **2** sync
   round trips (baseline old writer: **208** = 8 root + 200 client writes).
   Failing-before: temporary uncached writer failed at `208 > 4`. Pure cache
   store/change/removal/overflow tests in `backend/x11/x11_backend_tests.blood`.
   Residual scaling (not this item): per-map full `manage_client` arrange,
   spawn animation queue and bar repaint are still O(N²) for very large
   bursts; 100-window settle is ~2.7 s in the native test and no clients are
   lost/hung.

### Remaining / UX questions

1. **`SizeHints.constrain` overflow — FIXED** (`core/types.blood`).
   `SizeHints.sanitized` clamps every ICCCM hint field to `0..65535`;
   `constrain_with_aspect`/`constrain_aspect_size` sanitize hints and clamp
   input sizes to `1..65535` before arithmetic, so `base_width = i32::MIN`,
   negative increments or `i32::MAX` limits cannot overflow/trap. Regression:
   VM `absurd negative or extreme size hints cannot overflow constrain`
   (`core/types_tests.blood`).

2. **Aspect hints and `ResizeSelectedAspect`** — **resolved earlier on
   `wt/hints`** (already present in base `5e6e2b5`): `size_aspect_at`,
   `WindowProps`/`Client.min_aspect`/`max_aspect`, `size_hints_valid`, and
   aspect-constrained resize are implemented; the old §4 entry was stale.
   Wayland `WmwlProps` still has no aspect fields (xdg has no aspect hint).

3. **Pre-map `_NET_WM_STATE_ABOVE`/`BELOW`** — **UX-QUESTION / not
   supported in Rust native X11.** Checked Rust: `properties.rs`
   `update_window_type` reads only modal/fullscreen/maximized, `startup.rs`
   does not intern ABOVE/BELOW, and `inkill` etc. have no X11 above/below
   state. Rust Wayland's XWayland policy has an `is_above` path; Blood's
   `Client.keep_above` exists and `layout/arrange.blood` z-order projection
   honors it, but no X11 property currently populates it. Blood safely adopts
   and ignores pre-map above/below like Rust native X11. Product decision
   needed if ABOVE/BELOW should map to keep_above/keep_below stacking.

4. **Stale title/class after property deletion** — **UX-QUESTION**
   (`runtime/client_messages.blood` refresh skips empty title/class; Rust
   `parse_string_property`/`update_window_properties` mirrors the skip).
   Decide whether deletion should clear/fallback to class/placeholder.

5. **Missing `WM_CLASS`/`WM_NAME` placeholder** — **UX-QUESTION** (Rust
   returns `BROKEN = "broken"`; Blood defaults to `""`). Current tests verify
   bounded/managed behavior only.

6. **Override-redirect focus when nothing is selected** — **UX-QUESTION**
   (`runtime/events.blood` only reasserts focus when a managed window is
   selected; focused override-redirect menus/popups keep focus). Intentional
   for launchers/menus; needs product decision if denied.

7. **`SizeHints.is_fixed_size` OR semantics** — verified intentional Rust
   parity (fixed width **or** fixed height with positive minimums floats);
   noted, not a bug.

## 5. Test and build results

Commands from `instantwm/` with
`BLOOD_CC=clang-19 --db /home/benjamin/stuff/instantWM-blood/.blood`
and `TMPDIR=/home/benjamin/stuff/.tmp`:

- `blood check`: **ok**
- Focused adversarial suite (`wt/advx2`):
  `xvfb-run -a -s "-screen 0 1280x800x24" blood test --release --engine native -k "adversarial x11"`
  → picked=15 executed=15 passed=15 failed=0 skipped=0 refused=0.
  VM pure adversarial tests (`adversarial absurd...`, `adversarial sane...`):
  picked=2 executed=2 passed=2 failed=0. Initial wave focused run was
  picked=10 executed=10 passed=10 (VM 1/1 passed).
- Full VM (`blood test --engine vm`): picked=1409 executed=942 passed=942
  failed=0 skipped=0 refused=467 (refusal exit status 2 expected for
  host-effect tests).
- Full native under Xvfb
  (`xvfb-run -a -s "-screen 0 1280x800x24" blood test --release --engine native`):
  picked=1409 executed=1397 passed=1397 failed=0 skipped=0 refused=12
  (VM-only tape/property tests; exit status 2 expected).
- Release build: `ok: built instantwm.main -> instantwm`.
- Failing-before logs are under
  `/home/benjamin/stuff/.tmp/advx2-failbefore-task{1,2,3,4,6}.log`:
  task 1 native failed `assert !(g.w == 999 && g.h == 777)` (cap 128);
  task 2 VM failed `32 != 40` (old pending-unmap cap 32); task 3 native
  failed waiting for 2 managed windows (no XKillClient fallback left 3);
  task 4 native failed `-600 != 487` (no spawn sanity); task 6 native failed
  `208 > 4` (old uncached EWMH writer vs 2 round trips after cache).

## 6. Invariant checks used

`advx11_assert_sane` (native tests) asserts after every scenario:

- `Model.invariant_violations(model).is_empty()` (no duplicate clients, no
  stale stack/z-order/selected/focus-history ids);
- selected monitor window == real `XGetInputFocus` == `_NET_ACTIVE_WINDOW`;
- every visible managed client's server geometry/border == model
  geometry/border (true-fullscreen clients equal monitor rect, border 0;
  hidden clients are checked unmapped and parked offscreen by visibility);
- `_NET_CLIENT_LIST` equals the model client set exactly (buffer 256);
- no visible managed client unmapped (hidden ones deliberately unmapped).

Plus scenario-specific checks: override/input-only windows absent from model
and lacking `WM_STATE`/`_NET_WM_DESKTOP`; borderless border 0; extreme hint
fields parsed/bounded; dialog parent/modal focus handoff; close graceful
no-protocols vs known-without-delete vs advertised delete; 130-window
ConfigureRequest re-assert; 34-window hide/destroy pending-unmap storm and
post-storm self-withdraw; floating spawn auto/parent/explicit clamp/offscreen
positions; 100-window EWMH incremental round-trip count and properties;
grab/motion/pointer confinement; storm counts; next-client responsiveness.
