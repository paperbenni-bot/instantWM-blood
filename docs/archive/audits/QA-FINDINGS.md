# instantWM Blood 0.0.22 — QA findings (branch wt/qa, base f0a2842)

QA pass on both backends: X11 under Xvfb (1600x900x24) and nested Wayland
(Xvfb -> weston kiosk-shell -> `instantwm --backend nested`). Screenshots and
logs are under `/home/benjamin/stuff/.tmp/qa/shots/` and
`/home/benjamin/stuff/.tmp/qa/sessions/`. All observations below were made
with the QA worktree binary built from this branch (before/after the fixes
listed in section 3).

## 1. Prioritized bug list

Legend: **FIXED** = fixed on this branch with a regression test; **OPEN** =
documented only (belongs to a reserved/concurrently edited area, or needs a
design decision). Severity is user impact.

### Critical / high

1. **FIXED (critical, X11; fixed after this pass) — Bar receives no mouse clicks at all.**
   Fix: `X11Backend.MapWin` preserves the bar/helper event mask (BAR_EVENT_MASK)
   instead of overwriting it with the client mask. Regression test (native):
   `x11 bar MapWin preserves button mask and delivers clicks to Bar`.
   `backend/x11/x11_backend.blood` `MapWin` calls `select_input(win, CLIENT_EVENT_MASK)`
   (StructureNotify/FocusChange/PropertyChange only) for every mapped window,
   including bars. `paint_bars_tray` applies `MapWin(mon.bar_win)` on every
   paint, replacing the ButtonPress/ButtonRelease/Exposure/Leave mask set by
   `wm_create_bar_window`. `xwininfo -id 0x400001 -events` shows only
   StructureNotify/FocusChange/PropertyChange. Repro: click tag 2 (x=73,y=16),
   tag 3 (x=102,y=16), layout symbol (x=307,y=16), a title cell, or the status
   area on X11: nothing happens (hover still repaints via XI2 raw motion).
   Expected: tag switch / layout menu / title drag / status click. Actual:
   no-op. Evidence: `shots/x11e_clicktag2.png`, `shots/x11b_tag_click2.png`,
   `shots/x11e_hover3.png` (hover colour changes, click does not).
   Suspected fix: do not overwrite the bar event mask in `MapWin` (or skip
   `select_input` for `BarList` windows); belongs in `backend/x11/x11_backend.blood`.

2. **FIXED (critical, X11; fixed after this pass) — Client-window mouse bindings and click-to-focus
   are swallowed by clients.**
   Fix: ClientWin chords and plain click-to-focus are installed as passive
   grabs on every managed client window (`x11_grab_client_buttons`), with
   content clicks replayed after focus. Regression tests (native):
   `x11 client window grabs focus on plain click`, `x11 client window grabs
   drive super move and resize`, `x11 config-derived grabs dispatch super
   shift toggle and custom root chord`.
   `grab_bindings` installs `ButtonTarget.ClientWin` passive grabs on the root
   window only (comment: managed-window list is not exposed to the Backend
   interface). Clients that select ButtonPress (xterm, gtk) never deliver the
   press to the WM. Repro with `window.focus_follows_mouse=off`: focus xclock,
   move pointer over xterm term1, click: focus stays on xclock; click xclock:
   focus changes. Super+LMB drag on xterm/gtk does nothing; the same drag on
   xclock starts the tiled move preview. Evidence: session `x11b` commands
   (`after-click-term1` vs `after-click-xclock`), `shots/x11b_xclock_drag*.png`
   (works on xclock) vs `shots/x11b_drag_preview*.png` (no-op on xterm).
   Expected: click-to-focus and Super+LMB/RMB drags on every managed client.
   Suspected fix: install ClientWin grabs on each managed client window (and
   track map/unmap), replay plain clicks if needed; belongs in
   `backend/x11/x11_backend.blood`.

3. **FIXED (high, X11) — Floating interactive resize honors the grabbed edge and syncs the model.**
   `drag_step` in `backend/x11/x11_backend.blood` used to change `w/h` by
   `dx/dy` with `x/y` fixed, regardless of which edge/corner was grabbed.
   Repro: float a window, move pointer from its interior to the left hover
   band (x=402,y=400 for outer 405..1200), left-drag 50 px left. Expected:
   left edge moves left, width grows, right edge fixed. Actual: x stays 405,
   width shrinks from the right edge (xwininfo 690x650 while model/IPC still
   reports 790x650). Evidence before: `shots/x11d_leftband_drag2.png`,
   `shots/x11d_leftband_after2.png`; `xwininfo -id 0x80000c` vs IPC
   `Window List`. Fix: `c645503` added edge-aware `drag_apply` for the
   backend grab; Super+RMB floating resize now routes through the runtime
   `FloatDrag` policy with edge hit (`resize_edges_from_hit`), so X geometry,
   model geometry and `saved_float` stay in sync. Native tests:
   `x11 floating super right drag anchors the grabbed left and top edges`
   (asserts model and X geometry agree after Super+RMB) and
   `x11 hover drag resizes a floating window from every side and corner`
   (all sides/corners, including top-middle move handle).

4. **FIXED (high, X11) — Left-click drag on a floating hover band did nothing
   when approaching from outside over another client.**
   Repro: floating term1 outer (405,141)-(1200,796) over tiled xclock; move
   pointer from xclock (1000,700) directly to the left band (402,400), press
   and drag left: no offer, no cursor, no resize. Moving first into the
   floating window interior (600,400), then to the band, arms the offer and
   starts the (mis-anchored) resize. Cause: `hover_offer_update` only calls
   `hover_root_border_target` when `hovered` is None, but `client_at_root`
   returns the tiled window underneath; `hover_origin_candidate` requires a
   prior interior visit. Evidence: `shots/x11d_leftband_drag.png` (no change),
   `shots/x11d_leftband_drag2.png` (resize starts). Location:
   `runtime/mouse_runtime.blood` hover offer logic. Fix: the merged hover
   model now re-offers the topmost exposed floating band from the desktop
   (`44dcce1`) and hover-press commits a runtime floating drag with
   edge-aware geometry on both backends (`d582511`; tests `hover drag resizes
   a floating window from the right border`, `hover drag from the left border
   anchors the right edge and clamps minimum size`).

5. **FIXED (high, X11) — Tiled-drag insertion preview strips were 8 px black
   frames instead of 2 px theme-coloured hollow outlines.**
   Overlay strip windows were configured through the X11 backend's default
   `BORDER_PX=3` server border (black, never coloured) and painted before
   `MapWin` (X11 discards pixels drawn while unmapped). Repro: Super+LMB drag
   a tiled xclock; preview strips were 8 px thick black bands hiding tile
   borders and overlapping neighbours. Evidence before:
   `shots/x11c_move1.png`, `shots/x11c_preview200.png`; after fix:
   `shots/x11g_preview.png` (2 px #f9e2af strips at exact slot edges
   800..1599 x 33..899). Fix: `preview_strip_effects` in
   `runtime/mouse_runtime.blood` emits `SetBorder 0`, `Configure`, `MapWin`
   before `paint_bar`. Test: `preview strip effects clear border before
   configure and map`.

6. **FIXED (high, both) — Tiled-drag preview and dropped result disagreed for
   edge-band targets.**
   `plan_insertion` previewed `edge_candidate(candidate_index)` (scope
   candidates), while `apply_insertion` called `moved_beside` and ignored
   `candidate_index`. Repro on the nested 3-window tree: dragging xclockB to
   the middle of the term slot previewed rect x=1067..1600 (w=533), dropping
   produced x=1200..1600 (w=400). Evidence: `shots/x11c_preview600_srcB.png`
   plus final geometry in session log. Fix: `apply_insertion` now uses the
   same `edge_candidate` path as `plan_insertion`. Test: `applied insertion
   matches the planned preview slot for every target` (checks every target).

7. **FIXED (high, both) — First float was parked at the work-area top-left
   and ignored borders; saved-float rebase scaled size and could overflow.**
   `Client.resolve_float_rect` returned `c.geo` (x=0,y=33) for first float
   instead of centering, capped content to 3/4 work without subtracting
   borders, clamped using content width instead of outer width, and scaled
   saved size with work-area ratio. Repro: toggle floating on tiled term1
   (work 1600x867): got x=0,y=33,w=790,h=650; expected centered outer rect
   (402,141,790,644 + 3 px border). Evidence before: `shots/x11a_float.png`,
   `shots/x11d_floated.png`; after: `shots/x11g_float_centered.png` (x=600,
   y=141 for a 400x650 outer window, centered). Fix matches Rust
   `resolve_floating_transition` / `rebase_saved_position`. Tests: `first
   float centers the decorated window inside the work area`, `saved float
   rebase preserves size and outer containment`, `preferred floating size
   centers with borders`.

8. **FIXED (high, both) — Overview moved windows on screen but left model
   geometry stale, so hover selected the wrong card.**
   `arrange_monitor` overview branch computed `overview_arrange` on a clone
   and returned without updating `client.geo`. Repro: 4 windows, Super+E;
   IPC `Window List` still showed tiled geometry while screen showed cards.
   Hovering visible card C at (580,300) left model-selected B; hovering
   visible card B at (1000,300) selected xclock. Evidence:
   `shots/x11f_overview.png`, `shots/x11f_overview_hover580.png`,
   `shots/x11f_overview_hover1000.png`. Fix: sync `Client.update_geometry`
   for overview moves in `layout/arrange.blood`. Test: `overview arrange
   updates model geometry and hover targets moved cards`.

9. **FIXED (high, nested Wayland) — Window borders were offset/clipped and
   painted as a solid fill behind transparent clients.**
   `wmwl_configure` treated the model's outer x/y as the surface content
   origin, while `wayland_render.c` drew the border at `sx - border` and as a
   full filled rect behind the surface. Result: every content rect shifted
   3 px up-left, top/left borders clipped under the bar/screen edge, 3 px gap
   at right/bottom, and transparent clients (weston-flower) showed the border
   accent #89b4fa over the whole tile instead of the desktop. Evidence before:
   `shots/wl2_init3.png`, `shots/wl3_init.png`; after:
   `shots/wl4_init.png` (border ring at slot edges 0..2/397..399 etc,
   transparent flower shows clear colour (23,26,33)). Fix: inset surface by
   `border_w` in `wayland_window.c`; draw four ring strips in
   `wayland_render.c`. Test: `wayland border ring and content align with the
   outer rect` (native). Note: XWayland path (`wayland_xwayland.c`) was not
   edited (reserved); it may need the same inset check.

10. **FIXED (high, nested Wayland) — Bar overlays ignored Configure/Map/
    Unmap/Kill: preview strips stuck at (0,0), toggle_bar left a ghost bar,
    closed menus stayed painted forever.**
    `wmwl_configure/map/unmap/kill` only handled surfaces/XWayland windows;
    bar ids fell through. Repro: Super+LMB drag on nested Wayland: preview
    strips appeared at (0,0) with wrong sizes and stayed visible after
    release; `toggle_bar` expanded windows under a still-drawn bar; closing
    layout menu left a ghost menu that swallowed clicks. Evidence before:
    `shots/wl3_drag_preview.png`, `shots/wl3_drag_after.png`,
    `shots/wl3_togglebar.png`, `shots/wl2_menu_return.png`; after:
    `shots/wl4_preview.png` (peach strips at 800..1599 x 33..899),
    `shots/wl4_after_drag.png` (0 peach pixels), `shots/wl4_nobar.png`,
    `shots/wl4_bar_back.png`, `shots/wl4_menu_closed.png`,
    `shots/wl4_menu_reopen.png`. Fix: bar lifecycle in
    `wayland_window.c`/`wayland_bar.c`/`wayland_host.h` (mapped/dead state,
    desired vs active size, buffer-size tracking, slot reuse). Test:
    `wayland bars configure map unmap and kill cleanly` (native).

11. **FIXED (high, both) — Edge scratchpads got borders back from arrange and
    direction changes used the full monitor rect (including bar).**
    `effective_border` returned `old_border_width` (3) for edge pads despite
    promotion setting border 0, so edge pads drew borders and overflowed the
    work area (bottom edge outer y=906 on 900 px screen). Direction actions
    also computed geometry from `mon.rect` instead of visible content, giving
    bottom pad y=600 h=300 instead of y=611 h=289. Evidence before:
    `shots/x11f_edge_top.png`, `shots/x11f_edge_down.png`; after fix verified
    by tests. Fix: `layout/arrange.blood` returns 0 for edge scratchpads;
    `wm/actions.blood` uses `Monitor.visible_content_rect`. Tests: `edge
    scratchpad keeps border 0 through arrange and uses visible content`.

12. **FIXED (medium, both) — Regular scratchpad promotion ignored borders in
    its 50%x60% percentages.**
    `scratchpad_regular_rect` returned content 800x520 + 6 px border at
    (400,206), i.e. outer 806x526 shifted right/down, instead of Rust's
    decorated total 800x520 -> content 794x514 centered at (400,206).
    Evidence: `shots/x11f_scratchpad_shown.png` + IPC geometry. Fix:
    `wm/floating.blood` delegates to `regular_scratchpad_rect(...,50,60)`.
    Test: `regular scratchpad promotion includes borders in its percentages`
    (updated existing `wm/core_tests.blood` assertion 960 -> 954).

13. **FIXED (medium, both) — `SnapPosition.target_rect` shifted snap targets
    by +border on x/y.**
    For work (0,33,1920,1047), border 3, TopLeft returned x=3,y=36 instead of
    x=0,y=33 (outer rect overflowed right/bottom by 3 px). Fix in
    `core/types.blood`; updated `core/types_tests.blood` expectation. Note:
    `snap_advance` currently has no caller (see open item 18).

### Medium / low / open

14. **FIXED (critical, X11 menus; fixed after this pass) —
    Closing a WM-owned menu kills the WM's X connection; menus are not
    mouse/keyboard usable.**
    Current status: `KillWin` destroys windows owned by the WM connection
    instead of calling `XKillClient` on itself; menu overlay masks are
    preserved; choosers are external instantmenu processes (so they own their
    pointer/keyboard input) and IPC/action spawns are intercepted into the
    chooser. Regression tests: `x11 KillWin destroys WM-owned windows without
    killing the connection`, `direct menu action spawns are intercepted into
    the instantmenu chooser`, `wayland key policy consumes menu and overview
    keys`.
    - `wm_menu_close` emits `.KillWin(menu_win)`; X11 `KillWin` calls
      `XKillClient`, which kills the client owning the window — the WM itself.
      Repro: Alt+Tab opens window switcher; Super+Down then Super+Return
      confirms; menu closes, bars vanish and X grabs stop working while the
      process/IPC still says running. Evidence: session `x11e` after
      `x11e_winmenu_superkey.png`; root children dropped to 3 clients, bars
      destroyed.
    - Menu overlay windows are created via `create_bar(OVERLAY_MONITOR)` +
      `MapWin`, so X11 `MapWin` resets their event mask to CLIENT_EVENT_MASK
      (no ButtonPress). Clicking a menu row passes through to the client
      underneath (clicked row A focused client A; menu stayed open).
      `xwininfo -id 0x400002 -events` confirms no button events.
    - Plain keys (Escape/arrows) are not grabbed on X11, so they go to the
      focused client and do not navigate/close the menu; only globally grabbed
      chords (e.g. Super+Down/Super+Return) reach `wm_menu_key`.
    - IPC `RunAction layout_menu` / `window_menu` / `window_properties` spawn
      missing helper binaries (`instantwm-layout-menu` etc., wm.log errors)
      because `intercept_menu_spawns` only runs on key/button event paths.
      Layout menu is therefore unreachable on X11 (bar click dead + IPC spawn
      fails). Evidence: `shots/x11e_ipc_layoutmenu.png`,
      `shots/x11e_key_windowmenu.png`, `shots/x11e_winmenu_click.png`,
      `sessions/x11e/wm.log`.
    - On nested Wayland, menu mouse clicks are also ignored
      (`handle_button_press .Bar` routes to `apply_bar_press`, which only
      hit-tests the bar strip, not `wm_menu`), and `host_key` forwards every
      key to the focused client as well as the WM (Escape killed simple-shm
      while a menu was open). Evidence: `shots/wl2_layoutmenu_clickgrid.png`,
      `shots/wl2_after_esc.png`.
    - Wayland ghost-menu part is fixed by item 10; X11 kill/menu input remains
      open in reserved files.

15. **FIXED (high, nested Wayland) — Floating move/resize by mouse was dead.**
    `WaylandBackend.begin_interactive` is a no-op; `hover_press` used to clear
    the offer and rely on it, so border-band drags and Super+LMB free moves
    did nothing. Repro: float a window on nested Wayland, hover right border,
    left-drag 50 px: geometry unchanged (394x675). Evidence before:
    `shots/wl3_hover_band.png`, `shots/wl3_hover_band_after.png`. Fix: merged
    hover-drag runtime policy (`d582511`) owns `FloatDrag` in the runtime and
    applies `Configure` effects itself on Wayland too; tests `hover drag
    resizes a floating window from the right border`, `floating drag resize
    anchors opposite edges on every side and corner`, and `a client-targeted
    border press drags the resize`.

16. **FIXED (medium, both) — Border colour reflects focus and placement.**
    `BackendColors.for_theme` used to expose a single border pixel (theme
    `primary.fill`, #89b4fa) and `SetBorder` carried only width; focused tiled,
    unfocused, and focused floating windows all rendered the same blue.
    Rust uses `colors.border.normal` (#313244) for unfocused, `tile_focus`
    (#89b4fa) for focused tiled, `float_focus` (#a6e3a1) for focused floating.
    Evidence before: `shots/x11b_tile3.png` (long horizontal border runs at
    y=33..35 and y=885..899 all #89b4fa), `shots/wl4_init.png` (y=33..35 and
    y=897..899 all #89b4fa). Fix: `BackendColors` now carries
    `border.normal`/`tile_focus`/`float_focus` derived from
    `color_config_for_theme` (mirroring Rust's config names);
    `Effect.SetBorderColor { win, focused, floating }` carries the semantic
    state to every backend (emitted by arrange/manage, floating transitions,
    runtime ClientMessage/resize paths, IPC resize and preview strips);
    X11 tracks per-window colour code + floating tone in `BorderState` and
    paints via `XcbHost.set_border_color`; Wayland/DRM track the same in
    `WlBorderState` and pass the selected pixel to `WlHost.set_border`;
    `FocusWin`/`UnfocusWin` repaint old/new borders and `set_colors` repaints
    all tracked windows immediately (live `SetTheme` sync included). Repeated
    `SetBorder`/`SetBorderColor` with unchanged state sends zero X requests.
    Tests: pure `backend colors derive bar background and border from the
    theme palette`, `border colour selection covers focus and floating
    states`; native `x11 border colour follows focus, floating, theme and
    dedupes repeats` (queries real X border pixels through the minimal
    `wm_get_border_color` host hook), `wayland backend border colours follow
    focus, floating and theme` and `drm backend border colours follow focus
    and theme` (host `wmwl_test_border_get` query hook).

17. **FIXED — Unmaximize request on a tiled client now resolves floating
    geometry.**
    Regression test `net wm state unmaximize resolves floating geometry for a
    tiled client` (`runtime/focus_runtime_tests.blood`) sends
    `_NET_WM_STATE_MAXIMIZED_VERT/HORZ` add then remove to a tiled client and
    asserts the mode becomes Floating, geometry is re-resolved (centered/capped
    float rect, not the old tiled rect), and a matching `Configure` is emitted
    in the same event. Fullscreen requests already relayout via `dirty_layout`
    in the same event. Evidence of the original bug:
    `shots/x11f_maximize_C.png`, `shots/x11f_unmaximize_C.png`.

18. **FIXED (snap lifecycle on `wt/hints`; edge scratchpad hide animation;
    drag-to-edge and hot-corner snap entry on `wt/input2`).**
    Original finding: `snap_advance` had no production caller (no key/action/
    mouse path set `SnapPosition`), so snapping was unwired. Current branch:
    (a) `wt/hints` wired the snap lifecycle: `down_key`/`up_key` call
    `snap_advance_state` in Floating lenses (tiled layouts keep focus-stack
    cycling), `snap_advance`/`change_snap` save free geometry/border, restrict
    to work area with size hints, raise, warp pointer to the unresolved target
    centre and focus; `reset_snap` restores saved free geometry/border and
    raise and is called before snapped resize/move/drag paths; tile focus
    fallback remains. (b) Drag-to-edge snapping is wired for floating moves:
    `resolve_move_drop` classifies the left/right 50 px overlay zone in a
    floating lens and `finish_move_drop` commits `SnapPosition.Left/Right`
    (saving free geometry, configuring the half-screen target); corner snap
    targets are not part of Rust `resolve_move_drop` (no corner drag snap
    exists to wire). (c) `wt/input2` wires hot corners (`update_overlay_hot_corner`, latched with 20x4/40x30 hysteresis and startup-silent `Unseen` state so slow motion/jitter cannot thrash; tests `hot corner slow motion and boundary jitter cannot thrash` and startup-inside pure/native tests
    in runtime motion) to toggle the default edge scratchpad on the corner
    monitor without pointer warp (`toggle_edge_scratchpad_on_monitor`), firing
    once per entry and reversing pending edge hides. Animation part fixed as
    before: `edge_scratchpad_hide`/`toggle`/`show` actions route through
    `hide_scratchpad_pending` / `show_scratchpad_reversing`, runtime completes
    deferred `UnmapWin` via `complete_scratchpad_hides`, and edge-scratchpad
    transitions use Rust's 233 ms emphasized duration
    (`EMPHASIZED_ANIMATION_MS`). Tests: snap cycle/border save, reset raise,
    snapped resize/move restore, drag-drop snap classification, edge
    scratchpad hide/toggle/animation tests, and hot-corner pure/runtime motion
    tests (`runtime/input_gesture_tests.blood`).

19. **FIXED (low, nested Wayland) — All key events were forwarded to the
    focused client even when the WM consumes them.**
    `wayland_hostwin.c host_key` pushed the WM event and unconditionally called
    `key_send_to_focus`; menu/overview/gesture keys leaked to clients (e.g.
    Escape exited simple-shm). Evidence before:
    `sessions/wl2/logs/client_weston-simple-shm_*.log` ("simple-shm exiting"),
    `shots/wl2_after_esc.png`. Fix: with the Wayland policy wrapper active,
    `host_key` queues each key and waits for the Blood runtime's verdict
    (`Backend.key_policy` -> `wmwl_key_result`): consumed bindings/actions,
    menus, overview and gesture keys (including their repeats/releases) are
    withheld while unbound keys and inhibited/lock/exclusive-layer keys still
    reach the focused client. Tests (native): `wayland key policy withholds
    bound keys and forwards unbound keys`, `wayland inhibited shortcuts
    forward keys to the focused client`, `wayland key policy consumes menu
    and overview keys`.

20. **FIXED (low, both) — IPC `Window List` reported `"protocol": "X11"` for
    native Wayland windows.**
    Observed in nested sessions (`wl1`/`wl2` window JSON) while
    `Status.backend` correctly says `"wayland"`. Fix: the host reports each
    managed window's protocol (`wmwl_window_protocol`), the runtime records it
    on `MapRequest`, and the IPC snapshot uses it per window; `WindowProtocol`
    JSON names now match Rust's snake_case (`wayland`, `xwayland`, `x11`,
    `unknown`). Tests: `wayland key policy withholds bound keys and forwards
    unbound keys` (host + runtime), `ipc windows list reports per-window
    backend protocol`, `window protocol wire names match Rust snake_case`.

## 2. UX / design questions (not fixed; current behaviour may be intentional Rust parity)

- **`center_window` centers the content rect, not the outer border rect.**
  Floating term1 (790x650 content, 3 px border) centered in work 1600x867 got
  outer x=405..1200 (left margin 405, right 399) and y=141..796 (top 108,
  bottom 103). Rust `center_window` uses the same `geo.w/geo.h` formula, so
  this is likely intentional parity; evidence `shots/x11d_centered.png`.
- **Overview cards preserve unscaled tiled sizes and overlap heavily.**
  With four large windows the cards overlap and cover each other; this
  matches Rust's documented "unscaled card hand" design (`card_field_rects`).
  **User decision: intentional** — like a hand of playing cards, overlapping
  is the desired look. Do not change; keep as-is. Evidence
  `shots/x11f_overview.png`.
- **Floating layout lens leaves tiled windows at their previous geometry.**
  Switching from bottom-stack to `set_layout floating` left windows in their
  stacked rects (Rust `PresentationMode::Floating` only applies snap moves);
  it is a lens, not a per-window float conversion. Evidence
  `shots/x11e_floating_lens.png`.
- **Bar close button renders as a solid 20x16 pink block** on the focused
  title cell; this matches Rust `draw_close_button` (foreground fill + detail
  strip), but looks like an artifact without a glyph. Evidence
  `shots/x11d_init.png` (pixels 328..347, y6..21).
- **`toggle_fake_fullscreen` only arms fake-armed state** (no geometry/visual
  change until the client requests fullscreen), matching Rust's fake
  fullscreen policy; bar title badge uses a Nerd Font glyph that may fall back
  to a box if the font is missing. **User decision: intentional** — the top
  bar changes, nothing about the window appearance itself does. Do not
  change; keep as-is.

## 3. Fixes implemented on wt/qa

| File | Change | Regression test |
|---|---|---|
| `core/types.blood` | `SnapPosition.target_rect` no longer adds `+border` to x/y | `snap target rect` (updated), `snap target rect starts at the work corner...` |
| `core/model.blood` | `Client.resolve_float_rect` centers first float, subtracts borders from caps, contains outer rect, rebases saved float without scaling size | `first float centers...`, `saved float rebase...`, `preferred floating size...` |
| `layout/insertion_targets.blood` | `apply_insertion` uses the same `edge_candidate` scope/index as `plan_insertion` | `applied insertion matches the planned preview slot for every target` |
| `layout/arrange.blood` | Overview arrange syncs model `client.geo`; edge scratchpads keep border 0 | `overview arrange updates model geometry...`, `edge scratchpad keeps border 0...` |
| `wm/floating.blood` | `scratchpad_regular_rect` uses decorated total percentages | `regular scratchpad promotion includes borders...` |
| `wm/actions.blood` | `edge_scratchpad_direction` uses visible content rect | `edge scratchpad keeps border 0...` |
| `runtime/mouse_runtime.blood` | `preview_strip_effects`: SetBorder 0 + Configure + MapWin before paint | `preview strip effects clear border before configure and map` |
| `wayland_window.c`, `wayland_bar.c`, `wayland_host.h` | Bar Configure/Map/Unmap/Kill lifecycle, desired/active size, pixel buffer size tracking, dead slot reuse; surface content inset by border | `wayland bars configure map unmap and kill cleanly`, `wayland border ring and content align with the outer rect` (native) |
| `wayland_render.c` | Draw border as four ring strips instead of a filled rect behind the surface | same native border test |
| `wayland_tests.c`, `wayland_host.h`, `backend/wayland/wayland.blood` | Native host test hooks for bar lifecycle and border layout | above two tests |
| `wm/qa_regression_tests.blood` | New regression suite | all tests above |
| `wayland_hostwin.c`, `wayland_input.c`, `wayland_host.h`, `backend/wayland/wayland.blood`, `runtime/runtime.blood`, `runtime/backend.blood`, `session.blood` | Deferred key forwarding policy: consumed keys withheld from focused client, unbound/inhibited keys forwarded | `wayland key policy withholds bound keys and forwards unbound keys`, `wayland inhibited shortcuts forward keys to the focused client`, `wayland key policy consumes menu and overview keys` (native) |
| `wayland_hostwin.c`, `wayland_host.h`, `backend/wayland/wayland.blood`, `runtime/runtime.blood`, `runtime/backend.blood`, `session.blood`, `ipc/ipc.blood`, `ipc/ipc_server.blood` | Per-window protocol (Wayland/XWayland/X11) in IPC Window List; Rust snake_case JSON | `wayland key policy withholds bound keys and forwards unbound keys`, `ipc windows list reports per-window backend protocol`, `window protocol wire names match Rust snake_case` |
| `wm/actions.blood`, `runtime/runtime.blood` | Edge scratchpad actions use deferred hide/reverse; 233 ms emphasized slide duration | `edge scratchpad hide action defers concealment until slide finishes`, `edge scratchpad toggle action defers hide and reverses a pending slide`, `edge scratchpad slide animation uses the emphasized 233ms duration` |
| `core/startup.blood`, `core/model.blood`, `wm/manage.blood`, `wm/floating.blood`, `runtime/runtime.blood`, `runtime/mouse_runtime.blood`, `ipc/ipc_server.blood`, `backend/x11/x11_backend.blood`, `backend/wayland/wayland_backend.blood`, `backend/drm/wayland_drm.blood` | Focus/placement-aware border colours (`normal`/`tile_focus`/`float_focus`), `SetBorderColor` effect, X11/Wayland/DRM per-window colour tracking + repaint on focus/theme, Super+RMB floating resize through runtime FloatDrag | `backend colors derive bar background and border from the theme palette`, `border colour selection covers focus and floating states`, `x11 border colour follows focus, floating, theme and dedupes repeats`, `wayland backend border colours follow focus, floating and theme`, `drm backend border colours follow focus and theme`, `x11 floating super right drag anchors the grabbed left and top edges`, `x11 hover drag resizes a floating window from every side and corner` |
| `backend/x11/x11.blood`, `x11_window.c`, `x11_host.h`, `backend/wayland/wayland.blood`, `wayland_host.h`, `wayland_tests.c` | Minimal border-colour query test hooks (`wm_get_border_color`, `wmwl_test_border_get`/`WmwlBorderInfo`) | native border colour tests above |

Existing test assertions updated for intentional geometry fixes:
`core/types_tests.blood` (snap target x/y), `wm/core_tests.blood` (regular
scratchpad content width/height 954x622).

## 4. Test results

- `blood check`: `ok: check`.
- Targeted native run of the 11 new/updated regression tests: 11 picked, 11
  executed, 11 passed, 0 failed, 0 refused.
- Full VM suite (`blood test --engine vm`, `BLOOD_NO_VERDICT_CACHE=1`):
  665 executed, 665 passed, 0 failed, 339 refused (275 host-effects tests
  refused by the VM engine; 60+ superseded by other agents' concurrent runs
  on the shared store). Log: `/home/benjamin/stuff/.tmp/qa/vm-test2.log`.
- Full native suite (`blood test --release --engine native` under Xvfb
  :116): 983 picked, 971 executed, 971 passed, 0 failed, 12 refused
  (VM-only tape/property tests), exit status 2 as documented. Log:
  `/home/benjamin/stuff/.tmp/qa/native-test.log`.
- Follow-up `wt/borders` (border colours + Super+RMB model sync):
  `blood check` ok; full VM suite: 1071 picked, 751 executed, 751 passed,
  0 failed, 320 refused (native host effects), exit status 2; full native
  suite under Xvfb 1280x800x24: 1071 picked, 1059 executed, 1059 passed,
  0 failed, 12 refused (VM-only tape/property tests), exit status 2. Logs:
  `/home/benjamin/stuff/.tmp/borders_vm.log`,
  `/home/benjamin/stuff/.tmp/borders_native.log`.

### Wallpaper lifecycle follow-up (`wt/wallpaper`, base `7d0c834`, Blood 0.0.22)

- **Wayland/DRM/nested:** IPC `wallpaper` now routes into the runtime `WallpaperProcess` manager (`instantwm/services/wallpaper.blood`): rapid requests coalesce to one latest pending path, the tick launches exactly `swaybg -i <path> -m fill`, replacement spawns the new helper then kills/reaps only the owned previous helper (failed spawn keeps the old helper alive), helper exits are reaped with `wallpaper helper exited with ...` warnings on failure, missing swaybg logs `failed to launch wallpaper` without crashing, and session exit stops/reaps the helper with a 1 s bounded wait (TERM, timeout warning, forced owned-group kill).
- **X11:** remains a direct detached `feh --bg-fill <path>` spawn matching Rust's external setter; UX residual to review: unlike Rust's shared `reap_child_async`, Blood's detached spawn path does not wait, so a short-lived `feh` can remain a zombie until WM exit. Rust has no wallpaper config field or named action; none added.
- **UX sanity:** repeated rapid `instantwmctl wallpaper <path>` changes in a nested/DRM session leave one swaybg child on the latest path; switching wallpapers stops the previous helper; deleting swaybg leaves the WM running with an error log and the next request recovers once the binary exists. Native tests use a temp fake-swaybg script (no real swaybg needed).

### Native border/framing animation follow-up (`wt/anim2`, base `3453c51`, Blood 0.0.22)

- **Rust scope verified:** inspection of
  `src/backend/wayland/compositor/window/animations/{mod,transition,offscreen}.rs`,
  `render/borders.rs` and tree-wide animation code shows Rust's native motion
  transitions interpolate geometry, border width, near/far surface anchors
  and border-aware framing. There is **no opacity or scale animation** in
  Rust (`alpha_modifier` is a client protocol state); none was added.
- **UX sanity:** spawn/tag-slide/decorative-show/preview geometry stays as
  before; border-changing transitions (snap/maximize, floating<->tiled,
  fullscreen) now ease the border with the frame instead of snapping width at
  event time, and the final frame matches the static model rect and border
  exactly. Native runtime sequence (`runtime/animation_tests.blood`: border
  frames through a recording Backend at t=0/28%/end + idle cleanup) and a real
  X11 host geometry test (`backend/x11/x11_backend_tests.blood`: SetBorder +
  Configure frames produce matching X server geometry/border) pass. Floating
  toggle now restores the preferred border before resolving/centering the
  float rect (Rust `set_window_placement_from_policy` parity), avoiding a
  geometry mismatch between border 0 and the restored width.
- **Residual/UX questions:** (1) Rust's Smithay committed-size
  far-anchor placement, offscreen-resize configure timing and
  `WindowGeometrySync` acknowledgement bookkeeping are host-internal and are
  not modeled; Blood's Wayland host applies configured content size/border
  immediately and already uses the same outer-origin/content-size + border
  ring conventions. Anchors are ported, stored and queryable
  (`displayed_surface_location`), but normal host frames have committed ==
  frame so the far offset is zero. (2) Ease-out rounding matches Rust, so a
  default 3 px border can reach its target width before spatial progress ends
  (3→0 already rounds to 0 halfway); this is faithful but visually subtle.
  (3) X11 `SetBorder` re-applies cached geometry when width changes (one extra
  Configure request on a changing-width frame); Wayland `wmwl_configure` still
  emits per-size xdg configures every animation frame (pre-existing geometry
  animation behavior; Rust's single mid-animation configure is a host C
  residual outside this owner set).
- **Failing-before / validation:** temporary behavior-disable (skip per-frame `SetBorder` and displayed-border visibility override, source restored) failed targeted `runtime/animation_tests.blood` at VM 3 failures (picked=34 executed=23 passed=20 refused=11) and native 5 failures (picked=34 executed=34 passed=29); `blood check` ok; release build ok; full VM picked=1525 executed=989 passed=989 refused=536 0 failures (exit 2); full native release under Xvfb picked=1525 executed=1513 passed=1513 refused=12 0 failures (exit 2). Logs: `/home/benjamin/stuff/.tmp/anim2-vm-final.log`, `/home/benjamin/stuff/.tmp/anim2-native-final.log`, `/home/benjamin/stuff/.tmp/anim2-failing-before-vm.log` and `/home/benjamin/stuff/.tmp/anim2-failing-before-native.log`. UX sanity capture of the release binary under Xvfb confirmed managed floating XTerm/XMessage borders=3, CSD Gtk3-demo border=0, bar and work-area checks (capture harness also saw unrelated environment `ins-welcome` windows).

## 5. Environment / cleanup

All QA rigs (`x11_rig.sh`, `wl_rig.sh`) were stopped after capture; Xvfb
displays, weston, inner instantwm and clients started by QA were terminated.
No changes were made outside `/home/benjamin/stuff/.worktrees/qa` and
`/home/benjamin/stuff/.tmp/qa`.
