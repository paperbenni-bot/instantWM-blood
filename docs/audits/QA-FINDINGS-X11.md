# instantWM Blood 0.0.22 — X11 QA pass 2 (branch wt/qa2, base c001aa4)

Hands-on multimodal QA of the X11 backend under Xvfb 1600x900x24 with real
clients (`xterm`, `xclock`, `gtk3-demo`, `xmessage`, `kitty`), real
`instantmenu` choosers, `xdotool`/`xprop`/`xwininfo`, an XFixes cursor probe
(`xcursor`) and an EWMH ClientMessage probe (`netwm`). Screenshots and logs are
under `/home/benjamin/stuff/.tmp/qa2/shots/` and
`/home/benjamin/stuff/.tmp/qa2/logs/`; scenarios were also captured with
`scripts/capture_scenarios.sh` into `/home/benjamin/stuff/.tmp/qa2/scen/`.
Every before/after observation below was made on the QA worktree binary built
from this branch.

## 1. Prioritized bug list

Legend: **FIXED** = fixed on this branch with a regression test; **OPEN** =
documented only (reserved area or design decision). Severity is user impact.

### Critical / high

1. **FIXED (high, X11) — The WM saw no pointer motion over GTK / XI2 clients.**
   `run_x11` only called `select_input(root, ROOT_EVENT_MASK)`; the XI2 raw
   motion helper was only invoked by `backend/x11/x11.blood` `smoke()`. Core motion
   events are delivered to the client window under the pointer when that client
   selects motion itself (GTK3 selects XI2 pointer events on its toplevel, which
   also stops core motion reaching other core selectors). Consequences on the
   old binary: focus-follows-mouse did nothing over gtk3-demo, hover-resize
   offers/cursors could not arm over it, and overview card hover ignored GTK
   cards. Even after subscribing, `x11_core.c` tested
   `first_event + XCB_INPUT_RAW_MOTION` while libxcb returns XGE events as
   `XCB_GE_GENERIC` (35), so XInput2 events were dropped.
   Repro (before): launch xterm + gtk3-demo tiled; with xterm focused,
   `xdotool mousemove 400 400` over gtk3-demo: `Window List` stayed focused on
   xterm (`gtk3-demo` never got focus). Overview hover over a GTK card likewise
   did not select it. A second client selecting `PointerMotion` on the GTK
   window received no MotionNotify while the pointer was inside it.
   Fix: `x11_configure_root` now subscribes root XI2 raw motion in production
   (`session.blood`); `x11_core.c` decodes XGE generic events (extension opcode
   + event type) for `XI_RawMotion`/`XI_Motion`; `x11_input.c` adds
   `wm_xi_select_window_motion`; `X11Backend.MapWin` selects XI2 motion on every
   managed client (and `CLIENT_EVENT_MASK` includes core PointerMotion as a
   non-XI2 fallback). Test (native):
   `x11 root setup receives XI2 motion over clients that select XI2 themselves`.
   Verified live after fix: xterm ↔ gtk3-demo hover focus switches both ways;
   overview hover over GTK and non-GTK cards works
   (`shots/101_overview_fixed.png`, `shots/102_overview_hover_xterm.png`,
   `shots/103_overview_hover_gtk.png`, `shots/150_xterm_float_visible.png`).

2. **FIXED (high, X11) — Floating windows could be completely hidden behind
   tiled windows (z-order never synced).**
   `layout_all`/`focus_commit` emitted no `RaiseWin`; X11 stacking stayed in
   creation order. Repro (before): launch xterm then gtk3-demo tiled; focus
   xterm (click does not raise) and run `toggle_floating` → IPC reports xterm
   floating at (400,141) 794x644, but the screen still shows gtk3-demo full
   width over it (`shots/145_xterm_float_state.png`); the floating window is
   invisible and hover/press at its area hit the tiled window beneath.
   Maximized-lens focus also had no layer lead, and fullscreen did not raise
   above older windows. Fix: `z_order_projection` now promotes the focused
   window in the Maximized tiled layer and fullscreen layer; new
   `z_order_sync_effects` raises visible clients bottom-to-top in projected
   order (and bar windows last). It is emitted after every `layout_all` and on
   focus changes (`focus_commit`), and fullscreen transitions use the same
   ordering. Tests: `z-order sync raises floating above tiled and leads with the
   focused maximized tile` (VM), and the existing native
   `x11 fullscreen client message strips the border, fills the monitor and
   hides the bar` now also asserts the fullscreen client is stacked above the
   older tiled window. Verified live: floating xterm is now visible above
   gtk3-demo (`shots/150_xterm_float_visible.png`) and fullscreen covers xclock
   (`shots/131_fs_fixed.png` vs before `shots/82_fs_on.png`).

3. **FIXED (high, X11) — Tiled clients under-filled or overflowed their slots
   because ICCCM size hints were applied to tiled geometry.**
   `arrange_monitor` fed tile content rects through `SizeHints.constrain` and
   never clamped the result to the slot. xterm's cell increments (base 4x4,
   inc 6x13) shrank it to 790x849 in an 800x867 slot, leaving a 4 px right gap
   and 12 px bottom gap; bottom-stack left a 6 px horizontal band between
   tiles; single tiled xterm had a 5 px bottom gap. Conversely, overcommitted
   minimum hints (min 1000 in an 800 slot after tree softening) expanded the
   client back to 1000 and overlapped neighbours. Repro evidence (before):
   `shots/02_two.png`, `shots/03_three.png`, `shots/09_xmessage.png`,
   `shots/51_layout_tile.png`, `shots/51_layout_bottom-stack.png`;
   after (`shots/90_fixed_two.png`, `shots/scen` capture
   `scen/tiling_4/screen.png`): every tile outer rect touches its neighbour and
   the work-area edge, no black gaps. Fix: tiled and maximized layouts now fill
   the slot exactly; size hints remain applied to snapped floating geometry.
   Tests: `tiled clients fill their slot even with ICCCM increment and max
   hints`, `overcommitted minimum size hints never grow a tiled window past its
   slot` (VM). Live after: 2-window split both outer 800x867; single xterm
   1600x867; bottom-stack no row gaps; seam drag gives exact contiguous
   geometry (`shots/163_seam_after_latest.png`).

4. **FIXED (high, X11) — Overview was mouse-dead, did not commit the hovered
   card's tag on exit, and left floating windows parked at card positions.**
   - Left click on a card or empty desktop did nothing: Blood had no button
     press/release path for overview cards (`overview_confirm` had no callers).
     Repro (before): enter overview (`Super+E`), click selected card: stays in
     overview (`shots/104_overview_click_confirm.png`).
   - `CoreState.exit_overview(ToSelectedWindow)` focused the selected card but
     never switched the view to that card's tag; hovering a tag-2 card and
     exiting with `Super+E` stayed on tag 1.
   - `arrange_monitor` overview branch overwrote `client.geo` with card origins
     (needed for hover/IPC) but no original geometry was saved; tiled windows
     get re-arranged on exit, floating windows do not, so a floating xterm
     returned at card coordinates (observed 652,144 instead of 348,141;
     `shots/161_after_click_card.png`).
   Fix: `CoreState` saves client geometry on `enter_overview` and restores it on
   exit, emitting `Configure` for restored floating windows; `exit_overview`
   commits the selected card's tag view; runtime handles left press/release on
   overview cards (grabs the pointer, discards the replay, confirms on release)
   and exits restoring the previous view on empty-desktop left press
   (never spawning the root start menu). Tests:
   `overview confirm commits the selected card's tag and focus`,
   `overview exit restores floating window geometry instead of leaving card
   position` (VM). Verified live after: clicking a tag-2 GTK card exits to
   tag 2, focuses gtk3-demo at 1600x867 (`shots/113_overview_click_gtk_fixed.png`,
   `shots/114_after_click.png`); floating xterm restores 400,141 794x644
   (`shots/162_after_overview_restore.png`); empty desktop click exits overview
   without opening a menu (`shots/143_overview_empty_click.png`).

5. **FIXED (medium, X11) — `window.border_width_px` was ignored for newly
   managed clients, motif no-decoration hints were discarded, and a zero border
   preference could not persist.**
   `manage_client` hardcoded `BORDER_PX` (3) regardless of config; X11
   `read_props` folded `_MOTIF_WM_HINTS` decorations=0 into
   `props.border_width == 0`, which manage converted back to 3; and
   `effective_border` re-derived from `default_border` whenever
   `old_border_width == 0`, so `set_border 0` / borderless config came back.
   Repro (before): config set `window.border_width_px = 6`, spawn xclock:
   xwininfo showed border 3, content 794x861 (`shots/74_border6.png`). GTK3
   windows request `_MOTIF_WM_HINTS` decorations 0 (`xprop`: `0x2, 0, 0, 0, 0`)
   but still got a 3 px WM border. Fix: manage initializes
   `border_width`/`old_border_width` from configured `window.border_width`,
   treats motif decorations=0 (when `window.decor_hints` is on) as
   `is_borderless`, and `effective_border` reads the client's
   `old_border_width` preference directly like Rust's layout rule. Test:
   `manage uses configured border width and motif borderless hints` (VM).
   Verified live: a new xclock after reload with border 5 is 390x857 + 5 px
   border filling its slot (`shots/141_reload_newborder.png`); gtk3-demo
   is borderless CSD and fills its tile exactly (`shots/90_fixed_two.png`).

6. **FIXED (medium, X11) — Borderless/CSD floating windows could not be
   resized with the mouse; hover resize cursors were invisible over client
   windows.**
   - `client_outward_band_contains` required a visible border > 0, so after
     honoring motif no-decor a floating gtk3-demo (border 0) had no resize
     offer anywhere. Rust's `contains_resize_border_point` keeps the 30 px
     outward band for borderless windows. Fix: outward band works for
     borderless clients, only true fullscreen is excluded. Updated the existing
     `visible border ring geometry separates content from the drawn border`
     and `floating border ring hits every side and corner...` unit tests and
     verified live: dragging the right edge of floating gtk3-demo at 1210,400
     resized it width 800 → 890.
   - Hover offers only changed the root cursor; over xterm/GTK windows the
     client's own cursor (I-beam, etc.) stayed visible on every border zone,
     including the outward band over another client. Fix:
     `update_hover_offer` grabs the pointer with the projected resize/move
     cursor while an offer is active, updates/releases it when the offer
     changes or clears; `clear_hover_offer` releases it. Live cursor probe
     (XFixes) after fix on floating xterm: interior = xterm I-beam 9x16;
     left/right ring = distinct 16x15 arrows; top-left/right thirds = NW/NE;
     top-middle = move/fleur; bottom/SW/S = distinct; outward band over
     gtk3-demo = same resize cursor; after leaving border, grab is released and
     the client/bar cursor returns. Existing native hover-drag and border-click
     tests still pass.

7. **FIXED (medium, X11) — IPC `RunAction layout_menu` / `window_menu` /
   `window_properties` spawned missing helper binaries.**
   The runtime intercepted `instantwm-layout-menu` etc. only on key and bar
   event paths; IPC effects went straight to `apply_effects`. Repro (before):
   `instantwmctl action layout_menu` returned Ok but log said
   `instantwm: cannot launch 'instantwm-layout-menu': No such file or
   directory`; no menu appeared (`shots/73_ipc_layoutmenu.png`), same for
   window_menu/window_properties. Fix: IPC pending effects are passed through
   the same `intercept_menu_spawns` before applying, and `intercept_menu_spawns`
   preserves any effects returned by `wm_menu_open`. Test (native):
   `direct menu action spawns are intercepted into the instantmenu chooser`.
   Verified live with real instantmenu: IPC opens the 824x250 layout chooser,
   700x96 window switcher and 600x300 properties chooser
   (`shots/97_ipc_layoutmenu_fixed.png`, `shots/98_ipc_props_fixed.png`).

### Low / open / design questions (not changed)

- **FIXED on `wt/qares` — active-grab cursors share the themed root cache**:
  `x11_input.c` resolves every cursor shape once through libxcb-cursor
  (`xcb_cursor_context_new`/`xcb_cursor_load_cursor`, with an xcb glyph
  fallback) on the xcb connection; both root/bar cursor installation
  (`xcb_change_window_attributes` CW_CURSOR) and `wm_grab_pointer` reuse that
  cache, so active hover/grab resize cursors match the root themed glyphs and
  size. Native test: `x11 active grab cursor reuses the themed root cursor`
  (root and grab XIDs are identical per shape and distinct across shapes).
- **Config reload `window.border_width_px` only affects newly mapped clients**
  (existing clients keep `old_border_width`, matching Rust). If a user expects
  `Reload` / `config set` to restyle existing borders, that is a design
  decision (`shots/140_reload_gaps_fixed.png` shows gaps applying to existing
  windows while the new border width applies only to the newly spawned xclock).
- **FIXED on `wt/qares` — CSD/GTK edge grip press now resizes**: the X11
  backend interns/decodes `_NET_WM_MOVERESIZE` ClientMessages (`x_root`,
  `y_root`, direction 0 move / 1..8 edges, button) and the runtime starts the
  matching FloatDrag move/resize or tiled move/tree-resize drag (fullscreen
  and invalid directions ignored). Tests: pure `x11 backend client message
  decoding`, runtime `moveresize directions map to move and edge resize`,
  `net wm moveresize starts floating move and corner resize drags`,
  `net wm moveresize on a tiled client starts the tree move drag`, native
  `x11 net wm moveresize client message starts runtime move and resize drags`.
  (XWayland XWM does not decode it yet.)
- **FIXED on `wt/qares` — overview cards no longer clip off-screen**: unscaled
  card sizes are preserved and the overlapping card-hand look remains
  intentional, but card origins are clamped so a card that fits the work area
  stays fully inside it; cards larger than the work area anchor their top-left
  corner at the work origin instead of being pushed off-screen. Tests:
  `large overview cards clamp inside the work area and keep overlapping`,
  `oversized overview cards anchor their visible top-left inside the work area`.
- **Dragging a floating window by its title/bar cell to the bottom of the
  screen allows it to move partially off-screen** (observed xclock content
  y=600, outer bottom 1033 on 900 px screen; `shots/58_title_move_mid.png`).
  Matches Rust's unclamped active free move (`free_move_geometry` clamps only
  previews); decide whether to hard-clamp final free moves.
- **FIXED on `wt/qares` — bottom gesture strip paints only its strip content**:
  the 16 px height is kept (Rust UI metrics parity), but the bottom bar window
  now paints the status background plus the centered blended grab-handle pill
  (matching Rust `build_bottom_bar_buffers` / the X11 indicator window) instead
  of full bar tags/titles/status rows that were vertically clipped. Test:
  `bottom bar paints a background and centered handle without clipped text`.
- **Tooling note — `scripts/analyze_screenshots.py` does not pass on this
  tree**: 63 checks, 51 PASS, 12 FAIL. Border-colour checks expect #89B4FA on
  every border, but focus-aware border colours from commit 54454b9 make
  unfocused/floating borders normal/float colours; and tiling_3/tiling_4 expect
  border=3 for gtk3-demo, which now correctly gets border 0 from its
  `_MOTIF_WM_HINTS` decorations=0 request. The analyzer/capture expectations
  should be updated separately (not part of this QA fix set).
- **`maximize`/`unmaximize` EWMH on tiled windows** keeps the Rust "tile/float
  switch lie": adding maximize to a tiled window is a visual no-op and removing
  it floats the window at a resolved centered/capped rect. Regression test:
  `net wm state unmaximize resolves floating geometry for a tiled client`
  (`runtime/focus_runtime_tests.blood`).

## 1b. Follow-up QA residual fixes (branch `wt/qares`, base 4252850)

- **Super+client thresholded drag promotion (H6 residual) FIXED**: Super+LMB/RMB
  on clients (and configured `client_move_drag` / `resize_mouse_from_cursor`
  chords) now arm a `TitleDrag` capture and stay a click until
  `DRAG_THRESHOLD` (5 px) Manhattan motion; release below the threshold leaves
  geometry/tree untouched (Super+click focus preserved). Past the threshold
  tiled windows enter the tree move/tree resize drag, floating windows hand off
  to the shared `FloatDrag` move or hit-edge resize policy. Tests: `super left
  client drag arms as a click until the threshold`, `super left floating drag
  promotes to FloatDrag past the threshold`, `super right floating drag arms
  before edge-anchored resize`; existing native X11 xdotool Super+LMB/RMB drag
  tests updated with a threshold-crossing motion sample and passing.
- **CSD `_NET_WM_MOVERESIZE` FIXED** (pure decode + runtime + native X11 test,
  details above).
- **Themed active-grab cursors FIXED** (native test, details above).
- **Overview card off-screen clipping and 16 px bottom-strip clipping FIXED**
  (details above).
- **Systray DBusMenu `LayoutUpdated` auto-refetch FIXED**: `DbusChanges` now
  carries `tray_menu_layout_updated`; when a bar-hosted tray menu is open the
  runtime queues one `TrayMenuCommand.Refresh` per signal (coalesced), fetches
  `GetLayout` (no `AboutToShow`), updates the menu model only when rows changed
  (no repaint/refresh loop), and leaves identical layouts untouched. Tests:
  `tray LayoutUpdated queues one refresh and applies changed rows` (runtime),
  and the private-bus embedded watcher test asserts the layout-updated change
  flag.

## 2. User flows exercised (all on fresh Xvfb 1600x900x24 sessions)

- Startup, bar rendering, tag hover/click/underline, layout symbol click via
  real instantmenu, grid/bottom-stack/tile/floating/maximized layouts, reset
  rows, tag drag (moves focused window to target tag), bar drop of tiled window
  (Super+LMB drag onto tag), title drag reorder in bar, title click hide/show,
  title right-click properties, bar close-button click closes focused window.
- Floating toggle/center, top-middle move handle, 8 border-zone hover resize,
  outward-band drag over another client, floating-lens snap to left edge, title
  drag move (including off-screen parity note), window toggles, EWMH fullscreen
  add/remove, maximize/restore, close/reopen, spawn via IPC action.
- Overview enter via key, hover selection across GTK/non-GTK cards, click
  confirm (card and empty desktop), tag commit, floating geometry restore,
  `Super+E` exit.
- Scratchpad toggle/show/hide, centered 50%x60% geometry, bottom edge
  scratchpad direction/show, bar hidden (`Super+B`) work-area expansion and
  restore, bottom bar toggle.
- Focus follows mouse across tiled windows and GTK3 (before/after fix),
  hover-focus/mru last-client behavior, IPC Status/Window List/LayoutList/
  LayoutStatus/ModeList/Config Get/Set, config reload from TOML and removal,
  real instantmenu via key/bar/IPC, `quit` action cleanup.

## 3. Fixes implemented on wt/qa2

| File | Change | Regression test |
|---|---|---|
| `session.blood` | New `x11_configure_root`: root event mask + production XI2 raw-motion subscription. `run_x11` calls it. | native `x11 root setup receives XI2 motion over clients that select XI2 themselves` |
| `x11_host.h`, `x11_core.c` | Track XInput extension major opcode; decode `XCB_GE_GENERIC` XInput `RawMotion`/`Motion` events (was dead `first_event+opcode` branch). | same native test |
| `x11_input.c`, `backend/x11/x11.blood`, `backend/x11/x11_backend.blood` | New `wm_xi_select_window_motion`; `MapWin` selects XI2 motion on managed clients; `CLIENT_EVENT_MASK` includes PointerMotion fallback. | same native test |
| `layout/arrange.blood` | Tiled/Maximized arrangement fills slot directly (hints only for snap/floating); `z_order_projection` promotes focused maximized/fullscreen window; new `z_order_sync_effects`; `effective_border` reads `old_border_width` directly. | VM `tiled clients fill their slot even with ICCCM increment and max hints`, `overcommitted minimum size hints never grow a tiled window past its slot`, `z-order sync raises floating above tiled and leads with the focused maximized tile` |
| `wm/manage.blood` | `manage_client` uses configured border width, honors motif no-decor as borderless; `layout_all` appends projected z-order raises. | VM `manage uses configured border width and motif borderless hints`; full native stacking test |
| `wm/focus.blood` | `focus_commit` appends z-order raises when focus changes. | VM z-order test + native fullscreen stacking assertion |
| `core/core_state.blood` | Save geometry on `enter_overview`, restore on exit with `Configure` for floating windows; `exit_overview(ToSelectedWindow)` commits selected card's tag. | VM `overview confirm commits the selected card's tag and focus`, `overview exit restores floating window geometry instead of leaving card position` |
| `runtime/runtime.blood` | Overview card left press/release (pointer grab + confirm), empty-desktop click exits overview, fullscreen raises via projection, IPC effects intercepted for chooser menus; `intercept_menu_spawns` preserves effects. | VM overview/z-order tests; native `direct menu action spawns are intercepted into the instantmenu chooser`; native fullscreen test extended to assert stacking |
| `runtime/mouse_runtime.blood`, `runtime/mouse_runtime_tests.blood` | Outward band works for borderless floating windows (not fullscreen); hover offer pointer grab/cursor ownership and release on clear; `clear_hover_offer`/`hover_forget_window` need `Backend`. | Updated `visible border ring geometry...`, `floating border ring hits every side and corner...`; existing native hover drag tests pass |
| `backend/x11/x11_backend_tests.blood` | Added XI2 motion native test and fullscreen stacking assertion. | above |
| `runtime/menu_process_tests.blood` | Added direct menu action spawn interception native test. | above |
| `wm/qa_regression_tests.blood` | Added 6 VM regression tests for tiling fill/overcommit, border config/motif, overview tag/geometry, z-order sync. | all above |

## 4. Test results

- `blood check`: `ok: check`.
- Full VM (`blood test --engine vm`, shared store): picked=1125, executed=782,
  passed=782, failed=0, skipped=0, refused=343 (host-effect tests refused by
  the VM engine; refusal exit status 2 as documented). Log:
  `/home/benjamin/stuff/.tmp/qa2/vm.log`.
- Full native (`xvfb-run -a -s "-screen 0 1280x800x24" blood test --release
  --engine native`): picked=1125, executed=1113, passed=1113, failed=0,
  skipped=0, refused=12 (VM-only tape/property tests; exit status 2 as
  documented). Log: `/home/benjamin/stuff/.tmp/qa2/native.log`.
- Release build (`BLOOD_CC=clang-19 blood build --release`): `ok: built
  instantwm.main -> instantwm`.
- Screenshot harness (`scripts/capture_scenarios.sh`): captured all 7 scenarios
  successfully; analyzer 63 checks, 51 PASS, 12 FAIL due to stale border-colour
  and CSD border-width expectations (see open/tooling note above).

## 5. Environment / cleanup

All QA processes started for this pass (Xvfb :77, instantwm, xterm, xclock,
gtk3-demo, xmessage, instantmenu children) were terminated and the Xvfb :77
lock/socket removed. No changes were made to `/home/benjamin/stuff/instantWM-blood`
working tree or to worktrees other than `/home/benjamin/stuff/.worktrees/qa2`.
Scratch artifacts remain under `/home/benjamin/stuff/.tmp/qa2/`.
