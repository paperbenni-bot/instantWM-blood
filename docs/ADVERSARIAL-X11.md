# Adversarial X11 client robustness wave (branch `wt/advx`)

Base `98edcdb` (Blood 0.0.22). Worktree `/home/benjamin/stuff/.worktrees/advx`;
every Blood command used `--db /home/benjamin/stuff/instantWM-blood/.blood`
and `TMPDIR=/home/benjamin/stuff/.tmp`. Scratch artifacts/logs are under
`/home/benjamin/stuff/.tmp/advx-*`. The main
`/home/benjamin/stuff/instantWM-blood` working tree was not modified.

## 1. Client harness and tests

- `instantwm/test_clients/adv_x11.c` — reusable, dependency-light Xlib/Xext
  client (`gcc -std=c11 -O2 adv_x11.c -o adv_x11 -lX11 -lXext`). It writes
  unbuffered `WIN <id> <role>`, `READY`, `FOCUS_*`, `MAP`, `CONFIGURE`,
  `WM_PROTOCOL ...`, `GRAB/KGRAB`, `DONE`, `SKIPPED` lines to `--report PATH`
  so tests synchronize deterministically.
  Modes: `window` (generic flags: `--override`, `--input-only`, `--raw-hints`,
  `--hints-format`, `--state`, `--urgent`, `--never-focus`, `--take-focus`,
  `--no-protocols`, `--no-delete`, `--transient`, `--modal`, `--dialog-type`,
  `--argb`, `--shape`, `--borderless`, `--steal-focus`, `--title-len`,
  `--self-resize`, etc.), `dialog` (parent + transient/modal child), `multi N`
  (with `--drop-first-after`), `mapstorm N`, `destroystorm N`, `destroyrace N`,
  `popupstorm N`, `grab pointer|keyboard|confine`, `propschurn N`,
  `confstorm N`, `selftile`, `closecheck`, `badmessages`.
- `scripts/adversarial/README.md` — build/run notes for the harness.
- `instantwm/adversarial/x11_tests.blood` — 11 new regression tests (1 VM,
  10 native under Xvfb). Native tests compile `adv_x11.c` into a `TempDir` and
  spawn real clients against `X11Backend`. Every scenario checks
  `Model.invariant_violations(model).is_empty()`, X focus == model selection ==
  `_NET_ACTIVE_WINDOW`, `_NET_CLIENT_LIST` == managed client set, actual X
  geometry/border == model for every client (fullscreen: monitor rect), then
  proves responsiveness with a following client or event where applicable.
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
| Negative positions | **PASS tiled / OPEN floating** | Tiled client spawned at `-500,-400` is laid out inside the work area. Explicitly positioned/fixed *floating* client at `-600,-400` stays offscreen: Rust has `sane_floating_spawn_rect` (`src/client/geometry.rs:198-286`, called from `lifecycle.rs:174-182`), Blood `manage_client` lacks the port (`wm/manage.blood:104-150`) — documented pending. |
| Transient-for dialogs and modal windows | **PASS** | `dialog --modal` test: parent tiled, child floating with `transient_for == Some(parent)` and `is_modal`, focus on modal child; unmapping returns focus to parent. Non-modal transient child floats, focuses, returns focus on unmap. |
| Clients without `WM_CLASS`/`WM_NAME` | **PASS robustness / UX-QUESTION** | Clients map, manage, paint (bar paint exercised with empty titles), invariant checks pass. Placeholder differs from Rust (`BROKEN = "broken"` vs empty strings); flagged as UX/parity question, not encoded in tests. |
| Pre-map `_NET_WM_STATE` fullscreen | **FIXED** | Before: pre-map fullscreen client ended at work-area rect `0,33 1280x767` with bar visible (live `xwininfo`), because `animated_visibility_plan` republished underlying `c.geo` after the fullscreen `Configure`. Fix in `runtime/animation.blood:877-913`: visible true-fullscreen entries use the monitor rect unless overview is active; live now `0,0 1280x800` border 0 with bar logically suppressed; native tests. |
| Pre-map `_NET_WM_STATE` maximized | **PASS** | Real client with `_NET_WM_STATE_MAXIMIZED_{VERT,HORZ}` before map in floating lens enters `Maximized`, fills work rect, atoms advertised, invariants pass. |
| Pre-map `_NET_WM_STATE` above/below | **PASS safe / UX-QUESTION** | Clients are adopted and tracked normally, property preserved; stacking policy ignores above/below because `read_props` only extracts fullscreen/maximized/modal (`x11_backend.blood:2529-2536`, no `WindowProps` fields for above/below). Needs product parity decision. |
| Urgency hints | **PASS** | Urgent + never-focus client retains `is_urgent` and `WM_HINTS` urgency bit while never focused; focus clears urgency via existing path. Test also checks no focus steal. |
| Clients without `WM_DELETE_WINDOW` | **PASS safe / OPEN fallback** | `CloseGraceful` sends no message when `WM_DELETE_WINDOW` is absent; test verifies no message and WM stays consistent. Rust escalates to `XKillClient` (`src/backend/x11/kill.rs:9-79`); Blood `backend/x11_backend.blood:2355-2368` has no fallback — documented pending. |
| `WM_TAKE_FOCUS` clients | **PASS** | Real client advertises protocol, receives `WM_TAKE_FOCUS` ClientMessage on focus (report log) and holds X focus; close/delete protocol handling checked. |
| Multiple top levels in one process / same `WM_CLASS` | **PASS** | `multi 4` creates 4 top levels in one process; after client destroys the first, remaining 3 stay managed/focused/tracked, same class, invariants pass. Capacity limit >128 documented below. |
| ARGB / shape clients | **PASS** | 32-bit ARGB visual client (when Xvfb offers one; otherwise client reports `SKIP argb`) and XShape half-shaped client are managed/bounded/geometry-matched. |
| Pointer / keyboard grabs and confined pointer | **PASS** | Real clients grab pointer/keyboard/confined pointer; WM still maps/focuses a new client, pointer keeps arriving to grabbing client, pointer confinement respected, killing grab client releases grab/unmanages its window and focus stays consistent. |
| Clients resize themselves while tiled / ignore ConfigureNotify / configure storms | **PASS** | `selftile` requests 900x650 on ConfigureNotify (bounded 6 times, stays exact slot, exits cleanly); `confstorm 40` random geometry/border requests never move/shrink/upsize tiled client past slot; invariants/geometry checked while alive. |
| Map/unmap/withdraw storms and destroy-while-managed races | **PASS** | `mapstorm 20` remains one managed client; `destroystorm 16` ephemerals all removed, survivor managed/selected; `destroyrace 40` map+destroy-before-handle leaves model count unchanged; next client maps/focuses. |
| Property churn, malformed properties, stale properties | **PASS safe** | `propschurn 15` mutates bad UTF-8 title/class, state/hints, deletes title/class; `badmessages` sends bogus `_NET_WM_STATE` actions/unknown atoms/`_NET_CURRENT_DESKTOP`/`_NET_WM_DESKTOP`/`_NET_WM_MOVERESIZE`/tray opcodes plus self-transient modal mutation. Client stays tracked, valid UTF-8 strings, geometry/invariants consistent. Deletion keeps stale title (Rust filters empty titles too — parity; UX question). |
| Malformed event / error / property-notify bursts | **FIXED** | See §3.2/§3.3; host pump skips dropped events and WM-owned mirror echoes; direct host test verifies `ConfigureNotify`, async `XError`, non-owned `MapNotify`, root `_NET_CLIENT_LIST` echo are skipped while sentinel `WM_NAME` PropertyNotify and own `MapNotify` still arrive. |
| WM responsiveness / leaks | **PASS** | Storm group live RSS 17,464 → 17,692 KiB, fds 8 → 8, still handled ping client after 40-cycle storms; every native test ends with responsiveness/invariant checks. |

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

`x11_backend.blood` `next_event` calls `XcbHost.poll_event` and then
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

## 4. OPEN / pending items (files reserved by other agents)

These need edits in files the wave was told not to touch. Each entry gives
the exact location and proposed fix; no failing test was left in the suite.

1. **`SizeHints.constrain` overflow** — `instantwm/core/types.blood:398-424`
   (called with raw client hints from `instantwm/wm/floating.blood:163`).
   With `base_width = 0x80000000` (parsed as `i32::MIN`) and a normal
   floating resize, `w -= sub_w` overflows and traps. Proposed: clamp hint
   fields and use saturating arithmetic inside `SizeHints.constrain` (same
   `0..65535` clamp now used in `arrange.blood`), or sanitize at both X11
   `read_props`/`size_hints_at` and Wayland `size_hints` parse sites.
   Regression: pure test with negative/INT_MAX fields around
   `float_resize_step` + `constrain`.
2. **`ManagedWins` cap 128** — `instantwm/backend/x11_backend.blood:526-551`
   (check at `:1926-1929`). The 129th+ managed window is silently missing
   from the set, so its `ConfigureRequest` is treated as unmanaged and
   granted verbatim (a tiled window can move itself) and unmap/destroy
   bookkeeping misses it. Proposed: raise/remove cap (bounded model client
   count or warn-once + fallback), and add a 130-window native test asserting
   the 129th+ tiled window's ConfigureRequest is re-asserted.
3. **`PendingUnmaps` cap/stale entries** —
   `instantwm/backend/x11_backend.blood:479-520` and destroy branch
   `:1896-1921`: entries are only removed on a later `MapWin`; a hidden then
   destroyed window leaves a stale id occupying the 32-entry table, and past
   32 pending unmaps the table silently drops entries (risk of swallowing a
   future id-reused unmap or failing to suppress our own unmap). Proposed:
   remove the entry on `DestroyNotify` and explain/decrement on the second
   suppressed UnmapNotify; add a 33-window hide/destroy storm test.
4. **`CloseGraceful` missing XKillClient fallback** —
   `instantwm/backend/x11_backend.blood:2355-2368` sends
   `WM_DELETE_WINDOW` only when advertised and otherwise does nothing. Rust
   `src/backend/x11/kill.rs:9-79` reads protocols and, when protocols are
   known and `WM_DELETE_WINDOW` is not supported, escalates to
   `XKillClient` under a server grab. Proposed: port that two-step policy
   (`get_property32` protocols; if known without delete, `XcbHost.kill`
   under grab; never kill when protocols unreadable). Regression: `adv_x11`
   `closecheck --no-protocols` and `--take-focus` variants expecting either
   no destructive fallback for unreadable protocols or client exit for a
   known protocol list without `WM_DELETE_WINDOW`.
5. **Floating spawn position sanity** — `instantwm/wm/manage.blood:104-150`
   leaves explicitly positioned/fixed floating windows at arbitrary
   coordinates (live `-600,-400` stayed offscreen). Rust
   `src/client/geometry.rs:198-286` (`sane_floating_spawn_rect`, called from
   `src/backend/x11/lifecycle.rs:174-182`) centers automatic floating spawns
   over parent/work area and clamps/centers fully-offscreen explicit spawns.
   Proposed: port using `Client.resolve_float_rect` / explicit-position
   detection (`WM_NORMAL_HINTS` USPosition/PPosition); regression with
   `--raw-hints` fixed client at negative/offscreen coordinates.
6. **Aspect hints and `ResizeSelectedAspect`** —
   `instantwm/backend/x11_backend.blood:628-650` only reads flags min/max/
   inc/base (ignores `PAspect`, words 11-14); `Client.min_aspect`/
   `max_aspect` in `core/model.blood:335-336` are never populated;
   `SizeHints` in `core/types.blood:367-424` has no aspect fields/
   `constrain_with_aspect`. Known backlog parity item; adversarial clients
   with aspect-only or absurd aspect hints currently stay bounded because the
   hint is ignored. Needs parser + resize/rotate policy decision.
7. **Pre-map `_NET_WM_STATE_ABOVE`/`BELOW`** —
   `instantwm/backend/x11_backend.blood:2529-2536` reads only fullscreen/
   maximized/modal into `WindowProps`; `keep_above` exists on `Client` and
   `layout/arrange.blood` z-order projection supports `keep_above`, but
   `WindowProps` has no above/below fields and `read_props` never sets it.
   Decide whether above/below should map to `keep_above`/below stacking or
   remain ignored; add fields + z-order projection + tests if honored.
8. **Stale title/class after property deletion** —
   `instantwm/wm/client_messages.blood` (refresh_properties_outcome)
   `title_changed = !props.title.is_empty() && ...` and class/instance same
   pattern: deleting `WM_NAME`/`_NET_WM_NAME`/`WM_CLASS` leaves the last
   title/class. Rust `parse_string_property` also filters empty and
   `update_window_properties` mirrors the skip (`src/client/rules.rs:145`),
   so this is parity. UX question: should deletion clear/fallback to class or
   placeholder?
9. **Missing `WM_CLASS`/`WM_NAME` placeholder** —
   Rust returns `BROKEN = "broken"` (`src/backend/x11/constants.rs:52`,
   `properties.rs:406-416, 638-654`) for missing/invalid title and class;
   Blood `WindowProps` defaults to `""`. Current tests only assert bounded/
   managed behavior; decide desired user-visible placeholder.
10. **Hundreds of top-level windows scaling** — C host mirror-echo filtering
    removed the unbounded property-feedback stall, but each new window still runs `manage_client`'s full arrange + per-window
    spawn animations and bar repaint (O(N²) configure traffic) and
    `x11_write_ewmh` still emits every root/client mirror property per
    snapshot with synchronous checked property writes
    (`backend/x11_backend.blood:1031-1097`). Probe: 60 windows settle
    promptly; 100 windows ≈3–6 s and 140 windows ≈7–12 s before the next ping
    client is handled (eventually consistent, no lost clients/crash). Proposed:
    cache last-written per-window/client EWMH values (write only changed
    clients), coalesce per-monitor layout/animations during a drain burst, and
    bound the queued report/animation work; add a native 100-window
    responsiveness budget test once the hot path is split.
11. **Override-redirect focus when nothing is selected** —
    `runtime/events.blood` `event_focus_in` only reasserts the selected
    managed window when one exists; with no managed client a focused
    override-redirect menu/popup keeps focus. This is intentional for
    launchers/menus but needs a product decision if all override-redirect
    clients should be denied focus.
12. **`SizeHints.is_fixed_size` OR semantics** — verified intentional Rust
    parity (`src/types/geometry.rs:693-718`: fixed width **or** fixed height
    with positive minimums floats). Not treated as a bug; noted because a
    width-only fixed window floats with `is_fixed_size == true`.

## 5. Test and build results

Commands from `instantwm/` with
`BLOOD_CC=clang-19 --db /home/benjamin/stuff/instantWM-blood/.blood`:

- `blood check`: **ok**
- Focused adversarial suite:
  `xvfb-run -a -s "-screen 0 1280x800x24" blood test --release --engine native -k "adversarial x11"`
  → picked=10 executed=10 passed=10 failed=0 skipped=0 refused=0.
  VM pure test: picked=1 executed=1 passed=1 failed=0.
- Full VM: picked=1338 executed=900 passed=900 failed=0 skipped=0
  refused=438 (refusal exit status 2 expected for host-effect tests).
- Full native under Xvfb: picked=1338 executed=1326 passed=1326 failed=0
  skipped=0 refused=12 (tape/property VM-only tests; exit status 2 expected).
- Release build: `ok: built instantwm.main -> instantwm`.

## 6. Invariant checks used

`advx11_assert_sane` (native tests) asserts after every scenario:

- `Model.invariant_violations(model).is_empty()` (no duplicate clients, no
  stale stack/z-order/selected/focus-history ids);
- selected monitor window == real `XGetInputFocus` == `_NET_ACTIVE_WINDOW`;
- every managed client's server geometry/border == model geometry/border
  (true-fullscreen clients equal monitor rect, border 0);
- `_NET_CLIENT_LIST` equals the model client set exactly;
- no managed client unmapped (except deliberately hidden ones).

Plus scenario-specific checks: override/input-only windows absent from model
and lacking `WM_STATE`/`_NET_WM_DESKTOP`; borderless border 0; extreme hint
fields parsed/bounded; dialog parent/modal focus handoff; no protocol message
for clients without `WM_DELETE_WINDOW`; grab/motion/pointer confinement;
storm counts; next-client responsiveness.
