# instantWM Blood 0.0.22 — nested Wayland QA pass 2 (branch wt/qa3, base c001aa4)

QA run of the nested Wayland backend (`Xvfb 1600x900x24 -> weston --backend=x11
--shell=kiosk-shell -> instantwm --backend nested -> inner Wayland + XWayland
clients`) in `/home/benjamin/stuff/.worktrees/qa3` with scratch
`/home/benjamin/stuff/.tmp/qa3`. Clients: foot, weston-terminal, weston-flower,
gtk3-demo, gtk3-widget-factory, XWayland xterm; in-process protocol hooks and
the layer-shell `instantmenu`. All observations were made with binaries built
from this branch; before/after screenshots are under
`/home/benjamin/stuff/.tmp/qa3/{shots,rig/*/shots}`.

Legend: **FIXED** = fixed on this branch with a failing-before regression test;
**OPEN** = documented only (reserved/concurrently edited files, config design
or parity question).

## 1. Prioritized bugs

### Critical / high

1. **FIXED (critical, nested Wayland) — Floating xterm content vanished while
   only the border ring stayed visible on hover.**
   Repro: foot tiled + XWayland xterm spawned through IPC, click xterm,
   `toggle_floating` (outer 400,141 800x650), keep the pointer inside the
   client: content disappeared completely (green/grey border ring still drawn,
   interior showed the desktop/foot behind). Moving off and back to xterm
   restored it because focus change made XWayland commit a new buffer.
   Root cause: `wayland_render.c` `buffer_resource_destroy` cleared
   `s->buffer` and freed a client-destroyed `wl_buffer` even when it was still
   the surface's current on-screen content. XWayland destroys the released
   wl_buffer on focus changes; the cached texture/pixels must stay composed
   until a replacement attaches or the surface goes away.
   Evidence before: `shots/wl1_hover_center.png` (interior = 36,36,36,
   white 0.005%), `rig/wl1/logs/wm.log` (`buffer destroy buf=0x...f47680`
   immediately before the blank frame, `attach surface=3` only after refocus).
   After: `rig/wl2/shots/wl2_hover_reenter_top.png` (content 99.97% white
   through border -> centre -> top -> outside -> re-enter; `wl2_hover_*`).
   Fix: keep a current-content orphan buffer alive (resource==NULL, busy=0)
   until replaced/surface destroyed; free it in `buffer_send_release` once no
   surface shows it. Test (native): `wayland destroying the current buffer
   keeps content composed until replaced` (`test_orphan_buffer`, stages 1-5:
   red present -> destroyed while current -> still red -> green replacement ->
   destroy while busy still blue -> replacement). Failing-before log:
   `logs/orphan_failing_before.log` (stage 2).

2. **FIXED (high, nested Wayland) — Tiled minimum hints grew windows past
   their slots and overlapped neighbours; constrained slots were never
   solved.**
   Repro: 6 tiled clients including gtk3-demo (min_width 417) and
   gtk3-widget-factory (min_width 1415). `arrange_monitor` used unconstrained
   `tree.assign` slots and then `hinted_size` called `SizeHints.constrain`
   without clamping to the slot, so widget-factory grew to 1415 px over its
   50 px slot and covered the screen; with 4 clients gtk3-demo grew to 417 in
   a 394 px tile overlapping its neighbour. Rust parity
   (`TilingContext::slots` + `MoveResizeOptions::with_size_hints`) uses
   `soft_constrained_bounds`: honor minimums when the tree fits, ignore hints
   for that pass when it cannot, and clamp hinted size to the slot content.
   Evidence before: `rig/wl3/shots/wl3_6.png`, `wl3_6_afterwait.png`
   (focused widget-factory covering x=0..1420 at min_width 1415, gtk3-demo
   x=50..467 on a 50 px slot). After: `rig/wl4/shots/wl4_6b.png` (exact
   50/50/100/200/400/800 slots, no overlap), `rig/wl5/shots/wl5_layout_grid.png`
   (gtk3-demo's 417 px minimum allocated a 423 px slot, neighbours 386 px,
   exact 1600x867 partition). Configured sizes matched xdg configure logs
   (`rig/wl5/logs/{foot,wterm,gtk3demo}.log`: 794x861, 332x861, 417x861).
   Fix: `layout/insertion_targets.blood` exports `soft_constrained_bounds`;
   `layout/arrange.blood` solves constrained slots, gates minimums and hint
   application on `window.resize_hints && constraints_fit`, clamps hinted size
   to slot content, and maximized presentation ignores hints like Rust
   `maximized()`. Tests (`layout/arrange_tests.blood`): `tiled minimum hints
   allocate constrained slots without overlap`, `impossible tiled minimum
   hints are ignored and keep slot sizes`, `resize_hints off ignores client
   minimums and packs slots`, `maximized presentation ignores client size
   hints`, plus property `tiled arrange never overlaps tiles or leaves the
   work area for any hints` (native). Failing-before:
   `logs/arrange_failing_before_full.log` (6 of 7 executed VM tests fail;
   property test refused in VM, runs natively).

3. **FIXED (high, nested Wayland) — CSD subsurfaces with negative offsets were
   drawn outside their tile, leaving a 26 px empty band at the top of the
   tile and covering the neighbour above.**
   Repro: foot uses client-side decorations: main surface is its content
   (window geometry `(0,-26,w,h)`) and a titlebar subsurface at `(0,-26)` with
   nested button subsurfaces. `wayland_render.c` positioned subsurfaces from
   `s->sx/s->sy` (WM slot origin) instead of the parent surface origin
   (`sx - geo_x, sy - geo_y`), did not recurse into grandchildren (foot's
   min/max/close buttons vanished), and clipped each child to its own buffer
   instead of the root WM rect. Visible result: foot's titlebar drawn 26 px
   too high, foot's top 26 px showing the desktop (23,26,33) and its top
   border covered. In maximized presentation the same bug left a white xterm
   L-shape at the top/left where foot's geometry gap was. This is the class of
   "tile area != visible client area / empty space in the tile" report (for
   CSD subsurface clients; thunar itself is not installed here, GTK3
   gtk3-demo/foot CSD were exercised).
   Evidence before: `rig/wl5/shots/wl5_layout_grid.png` (foot tile y=470..494
   desktop #171a21 instead of content; titlebar pixels leaked at y=444..469),
   `rig/wl6/shots/wl6_maximized_focus1.png` (white xterm strip in foot's
   26 px gap). After: `rig/wl7/shots/wl7_grid.png` (foot titlebar + three
   buttons + content fill the full slot; no gaps), `wl9_border5.png`.
   Fix: `wayland_render.c` draws surface trees from each parent's composited
   origin with recursion and root-rect clipping (`draw_surface_quad_at`,
   `draw_surface_children`). Test (native): `wayland csd subsurface titlebar
   lands inside its slot and clips outside` (`test_csd_subsurface`: 20 px
   titlebar red, nested 10x10 blue button, 80 px green content, asserts pixels
   inside the slot and that nothing leaks above y=30). Failing-before:
   `logs/csd_failing_before.log` (stage 1).

4. **FIXED (high, nested Wayland) — Maximized presentation showed the wrong
   window on top, hiding the focused client; z-order projection lacked the
   focused/maximized tile rules and was never applied after arrange.**
   Repro: focus foot in a 3-window tag, `toggle_tiling_maximized`: bar/IPC
   reported foot focused and all windows at (0,33,1600,867), but the screen
   showed weston-terminal (a different window) with foot hidden underneath.
   Root cause: `z_order_projection` didn't lift the selected tile in
   Maximized presentation (nor `tiled_focus` when a floating/fullscreen/
   transient window owns focus), and `layout_all` never emitted `RaiseWin`
   for the projected order (Rust `sync_z_order` runs after every arrange).
   Evidence before: `rig/wl5/shots/wl5_maximized.png` (bar title foot focused,
   screen shows Wayland Terminal). After: `rig/wl6/shots/wl6_maximized_focus1.png`
   (foot visible), `wl6_maximized_next.png` (Super+J focuses gtk3-demo and it
   is drawn on top). Fix: `layout/arrange.blood` `z_order_projection` mirrors
   Rust `monitor_stack_layers`; `wm/manage.blood` `layout_all` appends
   `RaiseWin` in bottom->top projected order after visibility. Tests
   (`layout/arrange_tests.blood`): `z order projection raises the focused
   maximized tile and honors layers`, `z order projection keeps floating
   above tiled and the tiled focus on top`, `layout_all raises the focused
   maximized tile last`. Failing-before: same arrange log (3 z-order tests
   fail).

5. **FIXED (high, nested Wayland) — Shifted key chords never matched default
   bindings (Super+Shift+1..9 tag assignment, focus_last, etc.) and leaked
   the shifted symbol to the focused client.**
   Repro: focus a window, press Super+Shift+2: IPC still showed tags=1 and
   the window stayed on tag 1. Host key translation used
   `xkb_state_key_get_one_sym` (modified level): Shift+2 arrived as keysym
   `@` with MOD_SHIFT, while default keybinds expect keysym `2` + MOD_SHIFT.
   Rust uses `keysym.raw_syms().first()` (level-0 unshifted keysym plus an
   X11 modifier mask), same as the X11 backend's column-0 lookup.
   Evidence before: `rig/wl7/shots/wl7_after_tag2_set.png` (foot still tag 1);
   after: `rig/wl8/shots/wl8_after_settag2.png`, `wl8_view_tag2.png`
   (xterm moved to tag 2 and rendered alone full-work), and
   `rig/wl8/logs/wm.log` shows `code=3 keysym=0x32 mods=0x41` after the fix.
   Fix: `wayland_input.c` `xkb_raw_keysym` (keymap level 0, active layout) used
   by `wayland_hostwin.c` `host_key`. Test (native): `wayland shifted key gives
   the unshifted binding keysym` (`test_raw_keysym`: Shift+2 yields raw 0x32
   while modified state is 0x40). Failing-before:
   `logs/rawkeysym_failing_before.log`; existing `wayland headless input
   translation` expectation updated to level-0 `a` (0x61) with MOD_SHIFT.

6. **FIXED (medium, both backends) — Configured `window.border_width_px` was
   ignored: managed windows always took `BORDER_PX` (3) and motif-borderless
   hints were lost by arrange.**
   Repro: config `border_width_px = 5`, IPC Reload, launch a new window:
   IPC/model/xdg configure still use border 3 (gaps/layout from the same
   reload applied). `wm/manage.blood` set `c.border_width` from
   `props.border_width` or `BORDER_PX` instead of `config.window.border_width`;
   Motif `props.border_width == 0` only zeroed the field, so
   `effective_border` resurrected the default border. Evidence: reload with
   gaps 10 + border 5 gave geometry matching border 3 (`rig/wl8/shots/
   wl8_reload_gaps.png`); after fix `rig/wl9/shots/wl9_border5.png` (new
   foot+gtk3-demo get 790+10=800 outer slots with 5 px borders; IPC border 5).
   Fix: `manage_client` uses the configured width and sets `is_borderless`
   for Motif borderless clients. Test (VM, `wm/qa_regression_tests.blood`):
   `managed window takes configured border width, motif borderless still
   wins`. Failing-before: `logs/border_failing_before.log` (3 != 5).

### Medium / low / open

7. **FIXED (medium, nested Wayland; fixed on later branches) — IPC
   `RunAction layout_menu` / `window_menu` / `window_properties` still spawn
   missing helper binaries.**
   Fix: IPC pending effects pass through `intercept_menu_spawns`, which opens
   the instantmenu chooser and preserves any effects from `wm_menu_open`
   (same path as key/bar). Test: `direct menu action spawns are intercepted
   into the instantmenu chooser`.
   `qa3_ipc action layout_menu` logs `instantwm: cannot launch
   'instantwm-layout-menu': No such file or directory`; same for
   `window_menu` (`instantwm-window-menu`). Keyboard/mouse paths go through
   `intercept_menu_spawns` and work (bar layout icon opens the layer-shell
   instantmenu chooser, Super+X opens the window switcher, clicking Grid
   applies and Escape cancels without killing clients); IPC `RunAction`
   effects bypass interception in `ipc_server.blood`/`apply_effects`.
   Evidence: `rig/wl8/logs/wm.log` lines ~2422/8193,
   `rig/wl8/shots/wl8_layoutmenu_open.png` vs IPC error log. Belongs to
   `ipc/ipc_server.blood` / `runtime/runtime.blood` (reserved).

8. **FIXED (medium, XWayland — `wayland_xwayland.c` / `backend/x11/xwayland.blood`,
   branch `wt/xwlroot`) — XWayland root window published no EWMH properties,
   so xterm -fullscreen/-maximized never sent `_NET_WM_STATE` and stayed
   tiled.**
   Before: `xprop -root _NET_SUPPORTING_WM_CHECK _NET_SUPPORTED
   _NET_CLIENT_LIST _NET_ACTIVE_WINDOW` on the inner display returned only
   `_NET_ACTIVE_WINDOW` (set by the client or XWM? `_NET_SUPPORTING_WM_CHECK`/
   `_NET_SUPPORTED`/`_NET_CLIENT_LIST` are "not found"/"no such atom").
   `xterm -fullscreen` mapped as normal tiled 394x861; a direct `_NET_WM_STATE`
   ClientMessage (`x11msg.c`) did enter real-fullscreen (X window
   1600x900+0+0, bar covered, `real-fullscreen` in IPC). Evidence:
   `rig/wl8/shots/wl8_xterm_fullscreen.png` (tiled) vs
   `wl8_xterm_fullscreen_msg.png` (fullscreen via message),
   `wl8_xterm_unfullscreen_msg.png` (restores tiled). Failing-before
   regression run on this branch: the new native test
   `nested XWayland publishes root EWMH properties and syncs client state`
   failed at `_NET_SUPPORTING_WM_CHECK != 0` (`0 == 0`, before the fix).
   Fix: the XWM connection now interns and publishes the EWMH root surface:
   a `_NET_SUPPORTING_WM_CHECK` window with `_NET_WM_NAME` UTF-8 `"instantwm"`
   (and the matching root pointer), the full Rust `_NET_SUPPORTED` list,
   `_NET_NUMBER_OF_DESKTOPS`, `_NET_CURRENT_DESKTOP`, `_NET_DESKTOP_NAMES`
   (UTF-8 NUL-separated), `_NET_DESKTOP_VIEWPORT`, `_NET_DESKTOP_GEOMETRY`,
   `_NET_WORKAREA`, `_NET_CLIENT_LIST` and `_NET_ACTIVE_WINDOW`.
   `WaylandBackend.sync_ewmh` forwards the existing `ewmh_snapshot` through
   `wmwl_xwl_sync_ewmh` (deduped by snapshot hash), the XWM caches it so the
   root is populated before `WM_S0` starts serving queued clients and after
   Xwayland restarts, and the snapshot mirrors per-client `_NET_WM_DESKTOP`,
   `_NET_CLIENT_INFO`, `_NET_WM_STATE` (fullscreen/maximized/modal/hidden) and
   `WM_STATE`. Root ClientMessages `_NET_CURRENT_DESKTOP`, `_NET_WM_DESKTOP`,
   `_NET_ACTIVE_WINDOW` (including root-addressed targets) and
   `_NET_WM_STATE` are decoded to the existing runtime client-message path;
   `WM_CLOSE`/`_NET_CLOSE_WINDOW`, selection/clipboard and override-redirect
   menu focus are unchanged. Native tests in `backend/x11/xwayland_tests.blood`
   verify root properties before and after adoption, tag/desktop changes,
   root `_NET_CURRENT_DESKTOP`/`_NET_WM_DESKTOP`/`_NET_WM_STATE` messages,
   modal/fullscreen atom mirroring, X geometry on fullscreen, and a real
   `xterm -fullscreen` entering true fullscreen through EWMH.
   **Follow-up `wt/qares`:** XWayland `WM_TAKE_FOCUS` delivery is now
   implemented in `wayland_xwayland.c` (`xwl_send_take_focus` on
   `xwl_focus_win`, mirroring X11 `send_take_focus`: only clients advertising
   `WM_TAKE_FOCUS` in `WM_PROTOCOLS` receive the ClientMessage with
   `CURRENT_TIME`). Native test: `nested XWayland sends WM_TAKE_FOCUS to
   advertising clients` (advertising client receives the message; removing the
   protocol stops delivery).

9. **FIXED (perf) — `layout_all` no longer runs on every unbound key/button.**
   `event_key_press` now sets `dirty_layout`/`dirty_bar` only when a WM key
   binding matched (or portal shortcut handled), so typing in a terminal does
   not emit N `RaiseWin` calls per keystroke; `event_button_press` only dirties
   layout when the press produced effects (bar repaint stays dirty for tray
   hover/menu state). Test: `an unbound key press does not dirty layout or
   bar` (`runtime/runtime_tests.blood`). Also in this wave: `event_key_press`
   routes granted GlobalShortcuts portal triggers through `portal_backend_press`
   (key policy consumes the key, WM binding table stays quiet) and
   `event_key_release` forwards to `portal_backend_release`.
   Functionally verified no key leak earlier: Super+B toggled the bar while
   wterm's `wl_keyboard.key` log only saw the Super modifier (125), not 'b'
   (48); Super+Shift+2 moved the window without delivering '2' or '@'.
   Observed modifier presses are forwarded before a chord is consumed (client
   saw Super/Shift press; their releases can be dropped when focus moves to
   another tag), harmless in terminals but a possible stuck-modifier source.

10. **FIXED — Invalid TOML values were silently ignored and
    `config_errors` stayed empty.**
    `[window] border_width_px = -2` reloaded with no `config_errors` and the
    negative value was dropped to the default. Fixed: registry validation
    now reports `window.border_width_px`/`snap_threshold`,
    `layout.inner_gap`/`outer_gap`, `cursor.size`, `systray.pinning`,
    `fonts.text_family`/`icon_family`, non-positive font sizes and empty
    `tags.names` entries as errors naming the key; reload keeps the active
    configuration on any error (`reload_config`), matching Rust
    `resolve_config`. Unknown keys are rejected in the sections Rust marks
    `deny_unknown_fields` (`bar`, `focus`, `tags`, `monitors.*`); other
    sections ignore unknown keys just like Rust's serde structs. Test:
    `invalid negative and empty config values are reported instead of
    ignored` (`config/config_tests.blood`).

11. **UX/parity questions (not changed):**
    - Reload with a new `border_width_px` affects newly managed windows only;
      existing clients keep `old_border_width` (Rust reload also leaves
      client border fields alone, but users may expect live restyling).
    - Regular scratchpad promoted from a lone (borderless) tiled client is
      computed with `border_width` 0 and then gets the 3 px border from
      arrange: outer 806x526 at (400,206) instead of 800x520 (Rust uses the
      same `border_width` snapshot, likely parity).
    - Dragging a floating window down can leave part of it below the work
      area (no hard clamp; only edge snap).
    - After overview exit, hidden clients on other tags keep their overview
      card geometry in the model until their tag is viewed (re-arranged and
      reconfigured correctly when shown).
    - Overview card hand keeps the Rust z-order (focused card not lifted);
      large xterm card can cover neighbour cards until hover selects them
      (matches documented "hand of cards" intentional overlap).
    - XWayland fullscreen kept the client's original 1 px X border width in
      `xwininfo` while the model reports border 0; visual WM border is 0.

## 1b. Follow-up residual fixes (branch `wt/qares`, base 4252850)

- **XWayland `WM_TAKE_FOCUS` (item 8 residual) FIXED** — `xwl_focus_win` now
  sends the ICCCM `WM_TAKE_FOCUS` ClientMessage to X11 clients advertising it
  in `WM_PROTOCOLS`, alongside the server focus request; non-advertising
  clients get no message. Native test: `nested XWayland sends WM_TAKE_FOCUS to
  advertising clients`.
- **Overview card off-screen clipping FIXED** — unscaled card sizes and the
  intentional overlapping card-hand behaviour are kept, but card origins are
  clamped inside the work area when the card fits and anchored top-left when
  oversized. Tests: `large overview cards clamp inside the work area and keep
  overlapping`, `oversized overview cards anchor their visible top-left inside
  the work area`.
- **16 px bottom gesture strip clipping FIXED** — the strip now paints only
  its status background and centered grab-handle pill (Rust
  `build_bottom_bar_buffers` parity) instead of clipped full bar text. Test:
  `bottom bar paints a background and centered handle without clipped text`.
- **Systray `LayoutUpdated` auto-refetch FIXED** — open tray menus refetch the
  DBusMenu layout once per signal and only replace/dirty the model when rows
  actually changed (no loop). Tests: `tray LayoutUpdated queues one refresh and
  applies changed rows`, private-bus `LayoutUpdated` flag assertion.
- **Super+client thresholded drag promotion (H6 residual), CSD
  `_NET_WM_MOVERESIZE`, themed active-grab cursors** — same backend-neutral
  runtime fixes and tests as `wt/qares` X11 (see QA-FINDINGS-X11.md section
  1b).

## 2. Verified behaviour (no bug found)

- Tiling presets with 4 clients (tile/master-stack, grid, bottom-stack) all
  partition the 1600x867 work area exactly (sum 1,387,200 px, zero overlap);
  xdg configure sizes match IPC content rects (foot/wterm/gtk3-demo logs).
- Seam resize (left-drag seam from x=800 to 900) updates master and stack
  geometries and sends new xdg configures (694 px stack width) consistently.
- Super+LMB tiled drag: centre drop swaps occupants with a peach preview strip
  matching the drop; left-edge drop splits the master column with preview
  (0,33)-(532,899) matching final 533 px slot.
- Lone tiled bar-title drag promotes to floating (centred 1200x650, green
  focus border); dragging its bar title back to the bar re-tiles it
  full-work. Floating top-border move (+80,+60), right-border resize
  (794->844 anchored left), and NW outward-band corner resize
  (-40,-40: x/y -40, w/h +40) all keep model/configure/visible frame in sync.
- Scroll wheel: X11 wheel clicks 4/5/6/7 over weston-terminal arrive as
  `wl_pointer.axis_discrete(0,-1/+1)` and `(1,-1/+1)` with `axis()` ±10 and
  `frame()`, and the terminal content scrolls (4930 changed pixels).
- Edge scratchpad top create -> shown borderless 1560x289 at (20,33), hide
  slides to y=-256 and unmaps (no ghost at 0.8 s), show reverses,
  direction_down anchors at (20,611), create again restores to tiled.
  Regular scratchpad toggle/restore works (foot centred 800x520 content).
- tag bar clicks, tag keys, `toggle_bar` (hidden bar: tiled client y=0,h=900;
  restored: y=33,h=867), layer-shell layout menu (opens at bar symbol, Grid
  click applies 2-column grid and exits, Escape cancels without killing
  clients), window menu via Super+X, overview enter/hover/exit
  (Super+Shift+E restores tag view/tiling), config reload with valid TOML.
- Nine floating resize cursor shapes: `scripts/capture_cursor_shapes.sh
  --wm-bin .../instantwm` PASS, 9/9 distinct crops, masks and cursor patches,
  min pairwise mask XOR 179 px (log `logs/cursor_final.txt`, output
  `/home/benjamin/stuff/.tmp/qa3/cursor_out_final/metrics.json`).

## 3. Fixes implemented on wt/qa3

| File | Change | Regression test |
|---|---|---|
| `wayland_render.c` | Orphan current-content buffers stay composed until replaced/surface destroyed; `buffer_send_release` frees orphan once dropped | native `wayland destroying the current buffer keeps content composed until replaced` |
| `wayland_render.c`, `wayland_tests.c`, `wayland_host.h`, `backend/wayland/wayland.blood` | Surface tree composition from parent surface origin with recursive subsurfaces and root-rect clipping; `wmwl_test_csd_subsurface` | native `wayland csd subsurface titlebar lands inside its slot and clips outside` |
| `layout/arrange.blood`, `layout/insertion_targets.blood`, `layout/arrange_tests.blood` | `soft_constrained_bounds` exported; constrained tiled slots; hints gated by `resize_hints && constraints_fit` and clamped to slot; maximized ignores hints; z-order projection (`tiled_focus`, maximized selected, layers) | VM/property/native arrange tests in `layout/arrange_tests.blood` |
| `wm/manage.blood` | Manage uses configured border width, marks Motif-borderless clients `is_borderless`; `layout_all` raises projected z-order after visibility | VM `managed window takes configured border width, motif borderless still wins`, VM/native z-order tests |
| `wayland_input.c`, `wayland_hostwin.c`, `wayland_host.h`, `wayland_tests.c`, `backend/wayland/wayland.blood`, `backend/wayland/wayland_tests.blood` | Level-0 `xkb_raw_keysym` for WM binding chords; `wmwl_test_raw_keysym`; updated headless input translation expectation (level-0 `a` + MOD_SHIFT) | native `wayland shifted key gives the unshifted binding keysym` |

Failing-before logs: `logs/orphan_failing_before.log` (stage 2),
`logs/csd_failing_before.log` (stage 1),
`logs/arrange_failing_before_full.log` (6/7 VM tests fail, including both
z-order pure tests and layout_all raise test),
`logs/rawkeysym_failing_before.log` (native test fails on old modified
keysym), `logs/border_failing_before.log` (3 != 5).

## 4. Final test results (branch wt/qa3)

- `blood check`: `ok: check`.
- Full VM suite (`blood test --engine vm`): picked=1129, executed=543,
  passed=543, failed=0, refused=585 (exit status 2 expected; log
  `/home/benjamin/stuff/.tmp/qa3/logs/vm_final.log`).
- Full native suite (`xvfb-run -a -s "-screen 0 1280x800x24" blood test
  --release --engine native`): picked=1129, executed=1117, passed=1117,
  failed=0, skipped=0, refused=12 (VM-only tape/search tests, exit status 2
  expected; log `logs/native_final2.log`).
- Release build: `ok: built instantwm.main -> instantwm`.
- Cursor shapes: PASS 9/9 (see section 2).

## 5. Environment / cleanup

All QA rigs (`rig/wl1`..`rig/wl9`) and inner clients (foot, weston-terminal,
gtk3-demo, xterm/XWayland, instantmenu) were stopped; Xvfb/weston/instantwm
process groups terminated and reserved `/tmp/.X*-lock` + sockets owned by the
rig WM pids removed by `rig/down.sh` (wl9 cleanup run at end). No changes
were made outside `/home/benjamin/stuff/.worktrees/qa3` and
`/home/benjamin/stuff/.tmp/qa3` (shared Blood store used read/build with
`--db /home/benjamin/stuff/instantWM-blood/.blood` only).

## 6. Host props / spawn metadata residual wave (branch wt/hostwire, base 65616cf)

No nested-session UX regression was observed in this wave; the remaining audit residuals from `wt/auditgaps` were wired in the host/Blood seam:

- Wayland/DRM `read_props` now expose host launch metadata (Wayland SO_PEERCRED pid, XWayland `_NET_WM_PID`/`_NET_STARTUP_ID`) alongside sandbox metadata and xdg-toplevel-icon; `WaylandDrmBackend.read_props` shares the nested helper. Pending-launch matching therefore covers launched Wayland and XWayland windows.
- `xdg-activation-v1` host state mints single-use tokens (`wmwl_activation_token_mint*`, 5 s expiry, reuse rejected); nested Wayland/DRM spawns receive a fresh `XDG_ACTIVATION_TOKEN` through `Backend.spawn_env`, with an 8-token startup pool for autostart/exec spawns and portal shortcut actions routed through `apply_effects_rt`.
- Spawn env now sets `INSTANTWM=1` and `INSTANTWM_BACKEND=x11|wayland-nested|wayland-drm` exactly as Rust `startup/mod.rs`.

Residual/UX: Wayland activation-token startup id only reaches the surface when the child activates the token before props are read; otherwise peer-pid matching is exact (no descendant process-group walk like Rust). Startup pool tokens expire 5 s after session start and are not bound to the spawned `DESKTOP_STARTUP_ID`. `INSTANTWM`/`INSTANTWM_BACKEND` are child-env only (the WM does not mutate its own process env or D-Bus activation env). Portal shortcut actions go through `apply_effects_rt`, whose `intercept_menu_spawns` intercepts menu/draw requests (superseded by `wt/portalwire`). Full validation on this branch: VM picked=1299 executed=880 refused=419, 0 failures; native release under Xvfb picked=1299 executed=1287 refused=12, 0 failures; release build ok.

## 7. Portal shortcut wiring wave (branch `wt/portalwire`, base `3389444`, Blood 0.0.22)

X11 portal-trigger passive grabs, runtime trigger/reserved sync, and menu/draw
interception are wired and covered by pure + native tests:
- `Backend.sync_portal_triggers` (default no-op) + `X11Backend` separate portal
  grab/trigger state; `portal_grab_plan` resolves keysyms across current keymap
  keycodes × lock variants; `x11_reinstall_portal_grabs` ungrabs on change /
  withdraw / close / shutdown, honors grab cap/warning slot, and `grab_bindings`
  refreshes from stored triggers on MappingNotify/reload. Runtime
  `sync_portal_trigger_grabs` fingerprints `portal_backend_triggers` in
  `tick_dbus`, reload/config-change ticks, startup and loop shutdown;
  `tick_reload_and_theme` calls `portal_backend_sync` when live reserved
  chords change (`Config Set`/actions/reload).
- Native X11 private-bus test (`x11 portal shortcut grabs suppress client keys
  emit signals and release`) proves a granted chord is grabbed, reaches
  `event_key_press`, emits Activated/Deactivated, is invisible to a focused xev
  client, and releases on session Close and reserved withdraw. Native Wayland
  test (`wayland key policy consumes portal shortcut triggers`) proves key
  policy withholds the client press/release while signals arrive. Native
  `portal shortcut menu and draw actions are intercepted in runtime dispatch`
  and `config reload and config set sync portal reserved chords` cover the
  runtime paths.
- UX question (documented, not invented here): Rust's `src/shortcuts/ui.rs`
  opens an instantMENU approval list (Allow/Cancel + per-shortcut edit rows,
  `--input-only --initial-text` editor, conflict error menu); Blood's default
  stays headless auto-withdraw/auto-grant while `services/portal_prompt.blood` +
  `PortalBackend.interactive`/Request.Close remain available and tested
  (superseded by `wt/portalprompt`, see the final section). Minor residual: contested/unavailable
  X11 grab does not yet reject/withdraw the backend grant.
- Validation on `wt/portalwire`: `blood check` ok; release build ok; full VM
  picked=1400 executed=938 passed=938 refused=462 0 failures (exit 2); full
  native release under Xvfb picked=1400 executed=1388 passed=1388 refused=12
  0 failures (exit 2). Failing-before (temporary behavior-disable, source
  restored): no-op `sync_portal_triggers` failed X11 native test; disabled
  reserved sync failed config reload/Config Set test; removed menu interception
  failed portal menu test.

## 8. Adversarial Wayland robustness wave (branch `wt/wladv`, base `3389444`)

- New harness: `instantwm/wayland_adversarial_tests.c` (16 native hooks) +
  `instantwm/backend/wayland/adversarial_wayland_tests.blood` (1 VM + 16 native
  tests); full case table, failing-before evidence and OPEN items in
  [`docs/audits/ADVERSARIAL-WAYLAND.md`](ADVERSARIAL-WAYLAND.md). The focused
  `-k adversarial` native run passes all 28 tests (17 new Wayland + 11 X11).
- Host/protocol fixes relevant to nested QA sessions: subsurface cycles and
  outliving `wl_subsurface` UAF; nested popup dismissal/grab chains and
  serial-0 grab rejection; `wl_surface.set_input_region` hit testing
  (empty/partial/huge regions); shm stride overflow and dimension caps;
  viewport/alpha `no_surface` and viewport state reset; fifo/commit-timing
  error reporting, saturating huge timestamps, past timestamp consumption;
  dmabuf dimension/missing-plane validation and fd cleanup; single
  pointer constraint per surface and inert constraint objects; duplicate
  shortcuts inhibitor; xdg-activation ring slot stale metadata/expiry and
  dead-surface resolution; xdg configure serial ring (ack 0/duplicate
  rejected, out-of-order accepted); fractional duplicate error, output-config
  scale updates, compositor v6 `preferred_buffer_scale/transform`; saturated
  layer reserve/work-area and validation errors; transient-seat bound
  `wl_seat.release`; output config-head lifetime UAF and size caps; drag
  target/session-lock/focus clearing on surface destroy; icon teardown
  listeners; huge-scale logical size >=1.
- Updated existing tests for stricter protocol validation:
  `wmwl_test_popup_placement` now creates a real button serial;
  `wmwl_test_input_protocols` no longer holds confine+lock simultaneously.
- Residual/UX/parity: OPEN items 1-12 in
  `docs/audits/ADVERSARIAL-WAYLAND.md` §4 (subsurface sync/desync/stacking/input
  routing, buffer transform rendering and viewport `out_of_buffer`, positioner
  i32 wrap, xdg-shell v2 `reposition`/topmost-popup error, pointer-constraint
  activation/region commit semantics, shortcuts-inhibit active/inactive and
  menu/overview key policy, layer strict `invalid_size`/global v1,
  session-lock raw client test, defensive `wl_drm` dup-failure fix, buffer
  dimension cap policy). No change outside the allowed Wayland host/backend
  and docs files.

## Wayland render projection wave (branch `wt/wlrender`, base `7d0c834`)

Closes the nested-Wayland output scale/transform rendering + mirror_fit
contain/cover gaps without editing `wayland_host.h`, input/touch/xdg/drm or
the main working tree. Files: `wayland_render.c`, `wayland_hostwin.c`,
`wayland_output_ext.c`, `wayland_core.c` (geometry helpers),
`backend/common/monitor_policy.blood`/`_tests.blood`,
`backend/wayland/wayland.blood`, `backend/wayland/wayland_backend.blood`,
`backend/wayland/wayland_tests.blood`, new `wayland_render_tests.c` + `package.blood`.

- **Output scale/transform:** raw output framebuffer remains configured mode
  size; logical geometry is transformed mode / integer scale ceil. Renderer
  projects every scene quad + UV through the output transform inverse and
  scale; host pointer/touch raw coords invert the projection into root logical
  coords; `wmwl_screen`/`Backend.outputs()` report logical geometry while
  `WmwlOutput` keeps raw mode. Verified natively over normal/90/180/270/all
  four flipped transforms, scale 2, logical dims, raw corner pixels and
  pointer round-trip (9 cases).
- **Mirror fit:** pure `MirrorProjection` ports Rust `MirrorProjection::fit`
  (contain letterbox/cover crop, half-away round, truncating centered
  offsets, degenerate None), rotated fit via transformed dims, and unproject
  rejecting bars; renderer mirror path (`wmwl_set_output_mirror`) clips
  source overhang and bars, wired from `apply_monitor_config` for future
  multi-head; native pixels verify contain bars, cover crop, quadrants and an
  off-content element hidden. Single nested head cannot declare a distinct
  mirror source; DRM hardware mirror TODO(hw).
- **Buffer transform:** `wl_surface.buffer_transform` all 8 values rotate/swap
  content dimensions and UVs (non-square 90 swap verified natively);
  viewporter/alpha path composes. Client cursor surfaces remain ignored
  (`wayland_input.c pointer_set_cursor` + `WmwlPtr` cursor binding table not
  in owned files — exact residual patch needed there).
- **Residual/UX:** `xdg-output` logical_size still raw (`wayland_desktop_ext.c`
  unowned; needs `wmwl_output_logical_size`); image-capture transform event
  still normal and raw mode size; screencopy regions raw-coordinate;
  fractional scale rounds to int host ABI; output transform rotates scene
  inside raw mode host window and captures are raw-oriented (confirm desired
  screenshot UX vs upright capture); `wayland_surface.c` logical size ignores
  buffer_transform without explicit xdg geometry (unowned).
- **Validation:** `blood check` ok; release build ok; full VM picked=1452
  executed=961 passed=961 refused=491 0 failures; full native release under
  Xvfb picked=1452 executed=1440 passed=1440 refused=12 0 failures.
  Failing-before: base lacks new pure symbols/MirrorProjection; temporary
  behavior-disable (skip projection setup + ignore buffer transform, source
  restored) failed the 3 new native tests at scale quadrant mismatch,
  mirror pixels mismatch, and buffer transform 1 mismatch.


## Follow-up `wt/wltouch` (base 7d0c834, Blood 0.0.22)

Addressed the remaining Wayland input/gesture protocol gaps from H14/M13
without touching the renderer or X11 paths:

- **WM touch capture (`wayland_touch.c`, `backend/wayland/wayland_input_policy.blood`,
  `runtime/input.blood`, `wm/touch.blood`):** WM-owned contacts (bar cells,
  border rings, overview cards, sidebar/root) are deferred until Blood returns
  a deliver/consumed/captured verdict; clients keep normal `wl_touch` or
  pointer emulation when unclaimed. Captured contacts drive existing drags via
  pseudo motion and release codes 251/252; extra contacts stay native and
  cancel/destroy/session-lock paths are handled. Native hook
  `wmwl_test_touch_wm` + pure route tests + FakeBackend runtime drag/cancel
  tests; failing-before behavior disable failed at stage 1.
- **Tablet-v2 DRM/libinput wiring (`wayland_drm.c`, `wayland_tablet.c`,
  `backend/wayland/tablet_policy.blood`):** libinput tablet tools/pads translate into
  the existing tablet-v2 senders (descriptors, layout-confined axes,
  proximity/tip/button/frame, pad enter/button/ring/strip/mode, device
  removal); parent forwarding now carries group buttons/modes and flushes
  pending proximity. Native hook `wmwl_test_tablet_drm` + pure policy tests;
  failing-before type mapping disable produced type 322 vs 320. Hardware
  verification remains TODO(hw); installed libinput has no dial getter
  (host-injected only); `[[tablet_buttons]]` actions from libinput remain
  unwired.
- **xdg-toplevel-drag WM handshake (`wayland_desktop_ext.c`, `wm/touch.blood`,
  `wm/floating.blood`, `runtime/client_messages.blood`):** managed drags start
  a runtime `FloatDrag` (host suppresses direct relocation after ack=1, final
  drop rect persisted) or `TiledMoveDrag` (ack=2 host follows pointer, tiled
  target reorder / free-drop floating promotion + persisted rect); source
  loss/unmap cancels; legacy ack=0 direct path keeps old behavior. Native
  handshake hook + runtime float/tiled tests; failing-before disable failed
  at stage 2. Residual `xdg_toplevel.move`/`resize` serial handling TODO.

**UX question (not invented in code):** touch release currently leaves focus
on the press-time/bar-title click policy; should touch release instead focus
the drop target after a drag/card confirm or restore focus after a bar-title
click? Kept aligned with existing pointer behaviour pending product decision.

**Verification:** `blood check` ok; full VM picked=1458 executed=960 passed=960
refused=498 0 failures; full native release under Xvfb picked=1458 executed=1446
passed=1446 refused=12 0 failures; release build ok. Failing-before log:
`/home/benjamin/stuff/.tmp/wltouch-failing-before.log`.

## Wayland client cursor wave (branch `wt/cursor`, base `4eb4e1c`, Blood 0.0.22)

Closes the remaining client cursor rendering TODO from the wlrender wave in the
owned Wayland host files: `wayland_host.h`, `wayland_input.c`,
`wayland_render.c`, `wayland_hostwin.c`, `wayland_core.c`,
`wayland_image_capture.c`, new `wayland_cursor_tests.c` + `package.blood` entry,
new `backend/wayland/wayland_cursor_tests.blood`; docs only otherwise. The main
`/home/benjamin/stuff/instantWM-blood` working tree was not modified.

- **Protocol/lifecycle:** `wl_pointer.set_cursor` validates the latest enter
  serial (`WmwlPtr.enter_serial/has_enter`), same client, and role
  (`WM_ROLE_CURSOR`; conflicting roles post `wl_pointer.error.role`, and a
  cursor surface is rejected by xdg/layer/lock/subsurface/input-popup handlers);
  focus/current-surface gate; NULL surface hides; hotspot clamped to
  `[0, w-1]/[0, h-1]`; surface + hotspot stored per main seat with a
  wl_resource destroy listener; commit-generation sync per tick/render/capture;
  surface destroy, last-wl_pointer destroy and client disconnect fall back to
  the WM/compositor shape cursor. File descriptor/geometry residual: attach x/y
  hotspot decrement is not applied because unowned `wayland_surface.c` discards
  attach x/y.
- **Rendering:** committed cursor buffer only (`attach_pending ? held_prev :
  buffer`), logical size from buffer_scale/buffer_transform/viewporter,
  rounded origin `(pointer - hotspot)` through the wlrender output
  scale/transform projection, premultiplied ARGB blend
  (`GL_ONE, GL_ONE_MINUS_SRC_ALPHA`), opaque XRGB mode, draw above scene/bars and
  over session lock. Motion marks dirty while client cursor is effective; the
  parent compositor cursor is hidden with `set_cursor(NULL)` while active/hidden
  and restored on shape fallback. WM/Blood shape state remains stored and is
  never overwritten; client cursor applies while its client owns pointer focus.
- **Capture/export:** `host_cursor_rgba` exports effective client cursor
  snapshots (shm ARGB/XRGB and single-pixel, logical size, transform/scale/
  viewporter mapping, premultiplied RGBA, clamped logical hotspot) and returns
  0 for hidden/bufferless; `image_capture_cursor_changed` follows set_cursor,
  commit sync, destroy and disconnect. Output `paint_cursors` skips the manual
  pass while the scene readback already contains the client cursor overlay;
  toplevel frames still paint the exported snapshot. dmabuf cursor export was
  closed on `wt/capcursor` (see below); physical scaling of cursor-session
  snapshots on scale>1/rotated outputs remains residual (logical snapshot +
  raw-oriented capture, same as wlrender).
- **Tests:** `wayland_cursor_tests.c` + 5 native headless tests cover base
  quadrants/hotspot/negative+large clamp/premultiplied alpha/XRGB, stale
  serial, null hide, WM shape coexistence, replace, commit timing (uncommitted
  attach and bufferless surface), cursor buffer_transform 90, buffer_scale 2,
  surface destroy + abrupt disconnect fallback, focus leave/re-enter serial,
  output scale 2 and transform 90 projection pixels, role errors both ways,
  host_cursor_rgba snapshot, ext-image-copy-capture pointer-cursor session
  frames/live leave-enter, output paint_cursors single composite, and scaled
  snapshot. `blood check` ok; release build ok; full VM picked=1494
  executed=975 passed=975 refused=519 0 failures; full native release under
  Xvfb picked=1494 executed=1482 passed=1482 refused=12 0 failures.
  Failing-before: temporary behavior disable making `pointer_set_cursor` a
  no-op (source restored) failed all 5 new tests (cursor pixels remained
  background `204060`; export query returned the 16x16 shape cursor hot 0,0;
  role error not emitted); log `/home/benjamin/stuff/.tmp/cursor_failing_before.log`.
- **Residual/UX:** (1) wl_surface.attach x/y hotspot decrement on cursor
  surfaces not applied (unowned `wayland_surface.c` discards x/y); (2) dmabuf
  cursor surfaces render in scene but export/cursor sessions only support
  shm/solid; (3) cursor-session capture snapshot/hotspot/position are logical
  coordinates while captures are raw-oriented (scale>1/transform capture UX
  remains as wlrender); (4) WM non-default shape does not override a focused
  client cursor (Blood has no default/None distinction; Rust `icon_override`
  would show resize/crosshair over client surfaces) — UX question; (5) cursor
  subsurface trees not composited (single surface; Rust renders tree); (6)
  same-buffer re-attach before commit hides the cursor for that frame; (7)
  focus leave falls back to shape, re-enter re-shows the last stored client
  cursor even without a fresh set_cursor (new set_cursor calls still require
  the new enter serial).

## Protocol semantic residuals wave (branch `wt/proto4`, base `4eb4e1c`)

Worktree `/home/benjamin/stuff/.worktrees/proto4`; all Blood commands used
`--db /home/benjamin/stuff/instantWM-blood/.blood` and
`TMPDIR=/home/benjamin/stuff/.tmp`. Edited only owned files:
`wayland_surface.c`, `wayland_desktop_ext.c`, `wayland_xdg.c`,
`wayland_desktop.c`, `wayland_extra.c`, `wayland_input_ext.c`,
`backend/wayland/wayland.blood`, `wayland_more_protocol_tests.c`,
`backend/wayland/protocol_more_tests.blood`, `docs/architecture/PROTOCOLS.md`,
`docs/audits/ADVERSARIAL-WAYLAND.md`, `docs/architecture/PARITY.md`,
`docs/audits/RUST-PARITY-AUDIT-2.md`, and this file. `wayland_host.h`,
`wayland_core.c`, `wayland_input.c`, `wayland_render.c`, `wayland_hostwin.c`
and all other unowned files were not modified.

### Fixed

- **Buffer-transform fallback logical size:** `wayland_surface.c`
  `surface_logical_w/h` now swap buffer dimensions for transforms 1/3/5/7
  before dividing by buffer scale when no xdg window geometry is set (explicit
  geometry still wins). Native test covers 90/270/flipped 90/270, 180, invalid
  transform, scale 2 and geometry override.
- **Viewport advanced validation:** `wayland_desktop_ext.c` validates viewport
  state at commit: `out_of_buffer` when source exceeds the transformed/scaled
  non-NULL buffer extent (including a later smaller-buffer commit), `bad_size`
  for fractional source width/height without destination, NULL buffer skips
  `out_of_buffer`, viewport-destroy reset discards pending invalid state.
  Native tests use fresh clients for each protocol error and verify valid
  fractional-with-destination and reset states.
- **Positioner overflow:** `wayland_xdg.c` and `backend/wayland/wayland.blood` solve
  and geometry use i64 intermediates with clamped int32 outputs; solve keeps
  width/height >= 1; `popup_place`/`popup_configure_send` clamp coordinates and
  sizes. Cross-check grid extended to 1296 INT32_MIN/MAX cases; live extreme
  popup configures stay positive.
- **xdg-shell error/reposition/events:** `not_the_topmost_popup` on
  `xdg_popup.destroy` with a live child popup (posted on the client's
  `xdg_wm_base`), `reposition` positioner/mapped validation and
  `repositioned`-before-`configure` ordering, reactive resend gated to v3,
  version-gated v4 `configure_bounds` (logical output bounds) and v5
  `wm_capabilities` (maximize/fullscreen/minimize; window_menu omitted while
  show_window_menu is a no-op).
- **Layer-shell set_layer:** double-buffered side table applied on
  `wl_surface.commit` by `layer_surface_commit` (called from
  `wayland_surface.c`), moving mapped surfaces between layer lists and
  re-placing.
- **Pointer constraints state machine:** private per-constraint linked state
  defers `locked`/`confined` until focus + pointer focus + region containment
  (confinement may warp into its non-empty region; locks require actual
  containment without warp), deactivates on focus/pointer/region loss with
  `unlocked`/`unconfined`, makes oneshot constraints defunct/replaceable,
  latches non-NULL `set_region` on commit via `pointer_constraint_commit`, and
  emits `unlocked`/`unconfined` on surface destruction while keeping the
  resource inert for later destroy.
- **xdg-activation:** second `commit` and `set_serial`/`set_app_id`/
  `set_surface` after commit post `already_used` (matching Smithay/Rust).
- **Shortcuts-inhibit:** emits `active` on inhibitor creation (matching Rust
  `new_inhibitor`).
- New native tests (9) in `backend/wayland/protocol_more_tests.blood` /
  `wayland_more_protocol_tests.c`; existing Wayland protocol (135) and
  adversarial (17) test files still pass.

### Deferred / core-blocked / UX (honest residuals)

- **`xdg_wm_base` version bump (v3 reposition and v4/v5 events unreachable):**
  blocked on unowned `wayland_core.c:536` (`display_setup`) which creates the
  global at version `2`. Exact patch:
  `wl_global_create(h->display, &xdg_wm_base_interface, 5, h, xdg_wm_base_bind)`
  (change `2` to `5`). Handler code for reposition ordering/validation and
  configure_bounds/wm_capabilities is version-gated and ready; current v2
  advertised behavior remains per spec (no second popup configure at v2).
- **`zwlr_layer_shell_v1` version bump (`set_layer` request rejected by
  libwayland-server at v1):** blocked on unowned `wayland_core.c:537`
  (`display_setup`) which creates the global at version `1`. Exact patch:
  `wl_global_create(h->display, &zwlr_layer_shell_v1_interface, 4, h, layer_shell_bind)`
  (change `1` to `4`; XML supports v4 and on-demand keyboard interactivity is
  already handled). Native test exercises the real opcode when advertised
  version >= 2 and otherwise calls the same handler through
  `wmwl_test_layer_set_layer_request`. Layer `set_size(0, h)` leniency is
  preserved intentionally (strict `invalid_size` would break existing
  `tc_layer_map`/instantmenu-style bootstraps; policy/UX decision documented).
- **Pointer constraints:** `set_region(NULL)` applies immediately rather than
  on next commit to keep the existing adversarial regression (which sends
  `set_region(NULL)` without a commit) green; non-NULL regions are
  double-buffered. `set_cursor_position_hint` is stored but not double-buffered
  or applied on unlock. Activation uses protocol-permitted warp for
  confinement; locks with regions activate only on containment.
- **Shortcuts-inhibit:** no `inactive` event is emitted because there is no
  host user-recovery/deactivation path that restores shortcuts while the
  inhibitor resource lives (focus loss/unmap/surface destruction do not emit
  `inactive` per protocol); `seat` is ignored (single logical seat). Existing
  menu/overview inhibited-key suppression policy is unchanged (UX question).
- **Positioner failing-before note:** the old i32 `anchor_x + anchor_w` /
  offset / overflow arithmetic could wrap signed values on INT32 extrema; the
  new cross-check grid asserts clamped i64 parity and positive w/h.

### Failing-before evidence

Temporary behavior-disable (source restored afterwards; log
`/home/benjamin/stuff/.tmp/proto4-failing-before.log`) disabled 7 fixes and ran
`backend/wayland/protocol_more_tests.blood` release native:
`picked=22 executed=22 passed=15 failed=7`. Failing cases: activation token
after-commit case 0, buffer-transform logical size, layer set_layer buffering,
non-topmost popup destroy error, pointer constraints state, shortcuts active
event (`active=0`), viewport advanced validation. Positioner extreme tests
remained green because their code was not disabled in that run; the old i32
overflow is covered by the new 1296-case INT32_MIN/MAX cross-check grid and
live extreme popup test.

### Final validation (`wt/proto4`)

- `blood check`: **ok**; `blood lint` only pre-existing
  `layout/arrange.blood:538` clone warnings.
- Focused `backend/wayland/protocol_more_tests.blood`: 22/22 passed (native release).
- Existing `backend/wayland/wayland_tests.blood`: 135/135 passed;
  `backend/wayland/adversarial_wayland_tests.blood`: 17/17 passed.
- Full VM (`blood test --engine vm`): picked=1498, executed=975, passed=975,
  failed=0, skipped=0, refused=523 (exit status 2 expected; log
  `/home/benjamin/stuff/.tmp/proto4-vm-full.log`).
- Full native release under Xvfb:
  picked=1498, executed=1486, passed=1486, failed=0, skipped=0, refused=12
  (exit status 2 expected; log `/home/benjamin/stuff/.tmp/proto4-native-full.log`).
- Release build: `ok: built instantwm.main -> instantwm` (first attempt hit a
  shared-store concurrent ownership race; retry succeeded, log
  `/home/benjamin/stuff/.tmp/proto4-build.log`).


## Subsurface, cursor and session-lock residual wave (branch `wt/proto5`, base `3453c51`, Blood 0.0.22)

Worktree `/home/benjamin/stuff/.worktrees/proto5`; all Blood commands used
`--db /home/benjamin/stuff/instantWM-blood/.blood` and
`TMPDIR=/home/benjamin/stuff/.tmp`. Edited owned files only:
`wayland_surface.c`, `wayland_core.c`, `wayland_host.h`, `wayland_render.c`,
`wayland_input.c`, `wayland_hostwin.c`, new `wayland_subsurface_tests.c` +
`package.blood`, `wayland_cursor_tests.c`, `backend/wayland/wayland_tests.blood`,
`backend/wayland/wayland_cursor_tests.blood`, docs/QA/PARITY/PROTOCOLS. Unowned files
(`wayland_touch.c`, `wayland_tablet.c`, `wayland_input_ext.c`,
`wayland_desktop.c`, `wayland_xdg.c`, etc.) were not modified.

### Fixed

- **Subsurface synchronized commits + stacking (ADVERSARIAL §4 item 1):**
  per-surface cache of committed state for effectively synchronized
  subsurfaces (own sync flag or synchronized parent chain; recursive rule);
  cached state applies atomically when parent state applies, desynchronized
  commits and `set_desync` (when parent chain is desynced) apply immediately;
  child addition, `set_position` and `place_above`/`place_below` are
  double-buffered on the parent; committed child order includes children below
  the parent and sibling reorder consumed by draw/hit testing; destroy/unmap/
  parent-destroy ordering safe. Pixel/state tests cover sync invisible until
  parent commit, pending geometry, desync immediate, NULL-attach sync hide,
  nested sync (grandchild + child commits wait for root), unmap/remap and
  parent-destroy with cached child; stacking tests cover sibling reorder,
  below-parent and above-parent order/visibility.
- **Recursive subsurface hit testing/routing (item 2):** recursive tree hit
  test with parent-relative coordinates, per-subsurface committed input region
  intersection (partial + empty), root clipping/stack order, layer/popup/lock
  priority preserved, actual hit surface returned for pointer enter/motion/
  button and touch delivery with surface-local coordinates, root window id
  retained for WM events (`window_at` climbs root). Subsurfaces receive unique
  ids on role creation so per-contact touch tracking resolves them. Test covers
  pointer enter/motion/button WM id, partial/empty/reset input regions, sibling
  restack, nested grandchild, touch down/motion/up with local coords.
- **Cursor residuals (items from `wt/cursor`/WL2):**
  `wl_surface.attach` x/y (and `wl_surface.offset`, v5+ with non-zero attach
  raising `invalid_offset`) commit deltas decrement the active client cursor
  hotspot, with accumulation across commits and reset by fresh `set_cursor`
  (Smithay/Anvil semantics; clamps at draw/export). Cursor surface subsurfaces
  are rendered at cursor position in committed stack order with offsets, sync
  commits only apply on cursor-parent commit, and `host_cursor_rgba` exports the
  composited shm/solid tree bounding box. Native tests added for attach x/y
  decrement/accumulation/reset/clamp/export and cursor subsurface tree
  sync/offset/stacking/pixels/export; existing 5 cursor tests still pass.
- **Session-lock destruction regression (item 10):** raw client proxies
  (`wl_proxy_marshal_flags` + registry bind to `ext_session_lock_manager_v1`,
  no vendored client header) drive four destruction orders: lock-surface role
  resource then wl_surface; wl_surface then stale role resource; lock object
  destroy while surface/resource live; abrupt client disconnect while locked.
  Asserts `h->lock_focus`, `h->session_lock` and `session_locked` clear and no
  crash/stale pointer; no production code change was needed beyond existing
  `surface_free` hardening.

### Failing-before evidence

Temporary behavior-disable probes (sources restored; log
`/home/benjamin/stuff/.tmp/proto5-failing-before.log`):
- forcing `surface_effectively_sync() = 0` -> sync test fails stage 2
  (cached child state expected invisible);
- disabling `place_above`/`place_below` reorder -> stack test fails stage 2;
- disabling subsurface tree descent in `surface_tree_hit_at` -> hit test fails
  stage 1;
- disabling cursor attach-offset hotspot decrement -> cursor attach test fails
  ("attach x/y hotspot decrement wrong");
- disabling cursor subtree draw -> cursor subsurface test fails stage 3
  ("cursor subsurface offset/placement wrong");
- removing `h->lock_focus = NULL` on surface destroy -> lock test fails mode 1.

### Final validation (`wt/proto5`)

- `blood check`: **ok**
- Target native tests: `wayland subsurface` 3/3 passed;
  `wayland client cursor` 7/7 passed; lock destroy test passed.
- Full VM (`blood test --engine vm`): picked=1518, executed=979, passed=979,
  failed=0, skipped=0, refused=539 (exit status 2 expected; log
  `/home/benjamin/stuff/.tmp/proto5-vm-full.log`).
- Full native release under Xvfb: picked=1518, executed=1506, passed=1506,
  failed=0, skipped=0, refused=12 (exit status 2 expected; log
  `/home/benjamin/stuff/.tmp/proto5-native-full.log`).
- Release build: `ok: built instantwm.main -> instantwm` (log
  `/home/benjamin/stuff/.tmp/proto5-build.log`).
- UX sanity gate (`/home/benjamin/stuff/.tmp/nested_rig.sh` with the release
  binary under Xvfb 1600x900 + weston nested, launching `foot` (CSD subsurface
  shells) and `weston-terminal`): both stayed alive; 1600x900 screenshot
  captured (`/home/benjamin/stuff/.tmp/rig-1088694/shots/ux.png`, 93 KB, 6971
  distinct colours); wm.log showed only expected libEGL/MESA/ZINK warnings.

### Remaining residuals / UX questions

- dmabuf cursor capture export was closed on `wt/capcursor` (see the
  `wt/capcursor` wave section below);
- cursor capture snapshots/hotspots/positions remain logical and raw-oriented
  on scale>1/rotated outputs (same wlrender capture residual);
- same-buffer cursor re-attach before commit hides that frame;
- WM non-default cursor shape does not override a focused client cursor
  (confirm UX; Rust `icon_override` differs);
- focus leave/re-enter shows the last stored client cursor without a fresh
  `set_cursor` (new `set_cursor` still needs new enter serial);
- WM touch-capture mode auto-delivers touches hitting a subsurface of a
  toplevel (actual child/client/local coords still correct, but bypasses WM
  gesture claim) because unowned `wayland_touch.c` checks target role;
- non-cursor WM-managed surfaces store attach x/y deltas but WM geometry does
  not relocate on them; synchronized viewport/fifo/commit-timing staging is
  accumulated per commit rather than queued per commit; invalid place
  references are ignored (existing adversarial compatibility) instead of
  `BAD_SURFACE`.

## dmabuf client-cursor capture/export wave (branch `wt/capcursor`, base `b2b003f`, Blood 0.0.22)

Worktree `/home/benjamin/stuff/.worktrees/capcursor`; all Blood commands used
`--db /home/benjamin/stuff/instantWM-blood/.blood` and
`TMPDIR=/home/benjamin/stuff/.tmp`. Edited owned files only:
`wayland_render.c`, `wayland_hostwin.c`, `wayland_host.h`,
`wayland_cursor_tests.c`, `backend/wayland/wayland_cursor_tests.blood`, docs.
`wayland_image_capture.c` needed no production change: pointer-cursor session
frames already call `host_cursor_rgba`, and dmabuf frame targets already write
through their EGLImage/FBO.

### Fixed

- **dmabuf cursor export/readback:** `host_cursor_rgba` now accepts importable
  dmabuf cursor buffers (`dmabuf_supported` format/modifier check) and cursor
  surface trees containing dmabuf nodes. Query calls (`out == NULL`) return
  logical tree bounds/hotspot without rendering. Trees with any visible dmabuf
  node are rendered by `capture_cursor_tree_rgba` (`wayland_render.c`) into an
  offscreen RGBA FBO using the same `draw_cursor_surface_tree` path as the
  scene (premultiplied `GL_ONE/GL_ONE_MINUS_SRC_ALPHA`, buffer_scale/
  buffer_transform/viewporter source+destination, alpha modifier, child
  offsets/stacking, opaque XRGB draw modes), read back with `glReadPixels` and
  flipped to top-down RGBA. Preflight verifies every visible node's
  texture/EGLImage is usable; GL state (FBO/viewport/scissor/blend/active
  texture/pack alignment/projection/host dimensions/gamma) is saved/restored.
  Shm/solid-only trees keep the existing direct software export. Mixed trees
  (dmabuf root with shm, solid and dmabuf children) composite identically to
  the scene.
- **Capture sessions/live updates:** ext-image-copy-capture pointer-cursor
  sessions inherit dmabuf export through `host_cursor_rgba`; live
  enter/leave/position/hotspot events, constraint size updates, shm frame
  targets and dmabuf frame targets (written via EGLImage FBO) are covered by
  the new tests. `buffer_draw_mode` fallback now mirrors the Blood dmabuf XRGB
  opaque table for hosts opened without backend hooks.
- **Unsupported formats/modifiers/cleanup:** unsupported dmabuf modifier/format
  creation fails with `failed`; attaching the dead buffer is inert (no crash,
  no pixels, export returns 0), and destroying the cursor surface restores the
  shape cursor fallback. Surface/buffer destroy in both orders frees dmabuf
  `WmwlBuffer`s/EGLImages/textures with no leak (verified by counting
  `WM_BUF_DMABUF` entries in `h->buffers`).
- **Tests:** `wayland_cursor_tests.c` / `backend/wayland/wayland_cursor_tests.blood`
  add two native headless tests:
  `wayland dmabuf client cursor exports pixels and capture frames` (dmabuf
  export RGBA, scene pixels, cursor-session enter/position/hotspot, shm and
  dmabuf frame pixels, live buffer update, motion/hotspot/hide/enter, alpha
  export+scene blend, buffer_scale 2, buffer_transform 90, viewporter source
  crop + destination, unsupported modifier/format, cleanup/leak check) and
  `wayland dmabuf client cursor composites mixed subsurface tree` (dmabuf root
  + shm/solid/dmabuf children, overlap stacking, export bounds, cursor-session
  frame, synchronized dmabuf child commit timing, cleanup). Existing 7 cursor
  tests still pass; targeted cursor suite 39/39 passed.

### Failing-before evidence

Temporary disable of `capture_cursor_tree_rgba` (source restored; log
`/home/benjamin/stuff/.tmp/capcursor-failing-before.log`) failed both new
native tests:
- `dmabuf client cursor exports pixels and capture frames`:
  `instantwm[cursor-test]: dmabuf export failed`;
- `dmabuf client cursor composites mixed subsurface tree`:
  `instantwm[cursor-test]: dmabuf tree export pixels wrong`.

### Final validation (`wt/capcursor`)

- `blood check`: **ok**
- Targeted cursor native release: picked=39 executed=39 passed=39 failed=0
  refused=0 (log `/home/benjamin/stuff/.tmp/capcursor-target-final2.log`).
- Full VM (`blood test --engine vm`): picked=1533, executed=989, passed=989,
  failed=0, skipped=0, refused=544 (exit status 2 expected; log
  `/home/benjamin/stuff/.tmp/capcursor-vm-full.log`).
- Full native release under Xvfb: picked=1533, executed=1519, passed=1519,
  failed=0, skipped=0, refused=15 (exit status 2 expected; 3 refusals were
  concurrent shared-store `superseded K2 test run` entries; log
  `/home/benjamin/stuff/.tmp/capcursor-native-full.log`).
- Release build: `ok: built instantwm.main -> instantwm` (log
  `/home/benjamin/stuff/.tmp/capcursor-build.log`).

### Remaining residuals / UX questions

- cursor capture snapshots/hotspots/positions remain logical and raw-oriented
  on scale>1/rotated outputs (unchanged wlrender capture UX policy);
- fractional output scale remains integer host ABI;
- same-buffer cursor re-attach before commit hides that frame;
- WM non-default cursor shape does not override a focused client cursor
  (confirm UX; Rust `icon_override` differs);
- focus leave/re-enter shows the last stored client cursor without a fresh
  `set_cursor` (new `set_cursor` still needs new enter serial);
- non-opaque solid cursor software export retains its existing premultiply
  behavior while mixed dmabuf trees use the scene GL path;
- unsupported dmabuf cursor buffers draw/export nothing (no crash) rather than
  substituting a shape cursor while the client cursor is active;
- WM touch-capture mode auto-delivers touches hitting a subsurface of a
  toplevel; non-cursor WM-managed attach x/y relocation; synchronized
  viewport/fifo/commit-timing staging accumulated per commit; invalid place
  references ignored for compatibility.

## GlobalShortcuts approval prompt wave (branch `wt/portalprompt`, base `b2b003f`, Blood 0.0.22)

The Rust `src/shortcuts/ui.rs` instantMENU approval/conflict/editor flow is now
ported and wired into the portal backend runtime path:

- **Pure presentation model (`services/portal_prompt_runtime.blood`):** `portal_prompt_clean`
  drops control characters and instantMENU braces and bounds text (Rust `clean`);
  `portal_prompt_approval_entries` builds the exact Rust approval markup (blue
  app heading with `mdkeyboard`, explanation/Fade, Permission, Allow/Green check,
  Cancel, Bindings heading, per-shortcut `editN` rows with keyboard/keyboardoff
  icons and `Disabled` fallback, empty-request heading); conflict
  (`Resolve conflicting bindings before allowing` / `Back to shortcuts`) and
  binding-save error (`Binding could not be saved` / `Try again`) menus match
  Rust; `portal_prompt_menu_options`/`portal_prompt_menu_argv` reproduce
  `--border-width 4 --position center --insensitive`, reject-no-match outside
  the editor, cleaned `--placeholder`, `--width auto`, roomy `--line-height
  auto` only for ≤10 rows, `--lines` clamped 1..14, and the editor's
  `--input-only --initial-text <initial>` without `--reject-no-match`.
- **Runtime driver + single presenter serialization:** `MenuProcess` gained a
  portal session mode (`start_portal`/`poll_portal`, `is_portal`) reusing the
  same child lifecycle/feed/answer/reap machinery; `Runtime.portal_prompt`
  tracks the active request/stage/editor input. `portal_prompt_tick` is wired
  after `tick_dbus` in `runtime/loop.blood` (short `MENU_POLL_NS` while open).
  Pending backend requests queue behind any open WM/tray menu and present one
  at a time; while a portal prompt owns the presenter, `wm_menu_open`/
  `open_window_properties`/tray external hosting refuse rather than spawning a
  second child. Answers drive `portal_backend_prompt_step` (`BeginEdit`,
  `SetInput`, `Allow`, `Cancel`): Allow commits, emits `ShortcutsChanged`
  (and subsequent key presses emit Activated/Deactivated), and closes/unexports
  the Request with response 0; Cancel or empty dismissal answers response 1;
  `portal_backend_prompt_fail` provides the response-2 error path; edit
  invalid/conflict input shows the error menu and retries the editor with the
  previous text; approval conflicts show the conflict menu and return to the
  list. `Request.Close`/Session.Close/frontend loss removes the pending request
  and the next tick cancels/reaps the menu child.
- **Default + fallback:** `DbusRuntime.connect` sets `backend.interactive` via
  `portal_prompt_default_interactive`: visual prompt is the production path when
  `DISPLAY` or `WAYLAND_DISPLAY` is present and `instantmenu` is on `PATH`,
  matching Rust. Headless/no-display/no-presenter sessions, explicit
  `PortalBackend.interactive = false`, and spawn failures/missing binaries
  (`portal_backend_prompt_auto_allow`) use the deterministic headless
  auto-withdraw/auto-grant policy so requests never hang. Existing headless
  tests remain valid (direct `PortalBackend` defaults to `interactive=false`;
  new headless test sets it explicitly).
- **Tests (`services/portal_backend_tests.blood`):** pure markup/argv/line/room/mode
  tests; native fake-instantmenu tests for exact approval argv/stdin + Allow
  (`ShortcutsChanged`/Activated), Cancel response 1, edit flow with invalid
  retry (`--input-only --initial-text` initial and preserved previous text),
  conflict error menu, `ConfigureShortcuts` holding/cancel/allow,
  `Request.Close` dismissal + child reap, missing binary fallback, explicit
  headless no-spawn, WM-menu queueing + concurrent chooser refusal, and error
  response 2.
- **Failing-before:** temporary presenter-disable probe (source restored;
  log `/home/benjamin/stuff/.tmp/portalprompt-failing-before.log`) made the
  native interactive Allow test time out at response `999 != 0` with no reply,
  confirming the base path never presented UI (`portal_prompt_tick` early return).
- **Validation (`wt/portalprompt`):** `blood check` ok; targeted
  `portal prompt` native release picked=13 executed=13 passed=13 0 failures;
  targeted `portal prompt` VM picked=13 executed=3 passed=3 refused=10;
  full VM picked=1542 executed=990 passed=990 refused=552 0 failures (exit 2,
  log `/home/benjamin/stuff/.tmp/portalprompt-vm-full.log`); full native release
  under Xvfb picked=1542 executed=1530 passed=1530 refused=12 0 failures
  (exit 2, log `/home/benjamin/stuff/.tmp/portalprompt-native-full.log`);
  release build ok (`ok: built instantwm.main -> instantwm`, log
  `/home/benjamin/stuff/.tmp/portalprompt-build.log`).
- **UX sanity gate:** nested Wayland rig (`/home/benjamin/stuff/.tmp/nested_rig.sh`
  with the release binary under Xvfb 1600x900 + weston, running
  `/home/benjamin/stuff/.tmp/proto5_ux.sh`): `foot` and `weston-terminal` both
  stayed alive; 1600x900 screenshot captured
  (`/home/benjamin/stuff/.tmp/rig-1256860/shots/ux.png`, 93,053 bytes); wm.log
  showed only expected libEGL/MESA/ZINK warnings
  (`/home/benjamin/stuff/.tmp/portalprompt-ux.log`).
- **UX questions (explicitly for user confirmation):** (1) the production
  default is now Rust's blocking instantMENU approval/conflict editor when a
  display + presenter are available, replacing Blood's previous headless
  auto-grant; confirm whether this default should stay or headless auto-grant
  should remain/opt-in; (2) the prompt waits behind an already-open WM/tray
  chooser and refuses new WM choosers while active rather than preempting them;
  confirm precedence. **Residuals:** empty/EOF output cancels
  approval/conflict/error menus and disables a binding in the editor (Rust
  "empty disables"); a non-zero/Esc editor dismissal is not distinguished from
  an empty submit because `MenuProcess` completes on EOF without exposing child
  exit status; there is no 300 s dialog deadline (event loop stays responsive;
  Request.Close dismisses); unavailable/contested X11 grabs still do not reject
  the backend grant (pre-existing Rust `reject_trigger` residual).
