# PERF-NOTES - hover latency and launcher failures (investigation of 8b71d22)

Investigation only: no source file was changed. Everything below was measured on
clean snapshots (`git archive <commit>`, never the working tree, which another
agent was editing). The only file added to the repo is this one.

Environment: Blood 0.0.19 (`#5e13f0cd`), clang-19, Linux 6.8, Xvfb + weston
13.0.0 for the nested rig. Host: `benjamin`, 32 vCPU KVM.

## TL;DR

1. **Hover latency is real, and it is in the nested host, not in the WM's
   handler.** In a nested session one hover-changing motion costs **~33 ms**:
   ~16-19 ms inside `Backend.next_event()` plus ~15-20 ms inside
   `Backend.flush()`. Both are `eglSwapBuffers` in `wayland_host.c`.
   `wmwl_poll_event()` calls `pump()` for *every* event fetched, and `pump()`
   renders (and vsync-waits) whenever the host is dirty. A 1210-event backlog
   spent **12.8 s** inside `next_event()` in one iteration.
   On X11 the same hover change costs **0.3-0.7 ms** (no swap in the event path).
2. **No regression was found among the five listed commits.** Every hover
   metric is flat across 7407f0a / 6e61843 / b1dcee5 / 1c67cfd / 8b71d22
   (tables below). The latency is a structural property of the nested host +
   full-bar repaint, present in all measured commits.
3. **Enter and the start menu are launcher/environment failures, with one WM
   robustness bug.** `instantstartmenu` and `instantmenu` do not exist on this
   machine; `ins launch --terminal` therefore fails with rc=2, and the WM
   silently discards the spawn error. `ins terminal` is X11-only (GLFW), and the
   nested session correctly clears `DISPLAY` for children, so no terminal can
   start there. The WM's key/click routing itself works (captured argv below).

## Method

* Snapshots: `git archive <commit> | tar -x -C /tmp/opencode/snap-<commit>`.
* Build: `cd /tmp/opencode/snap-<commit>/instantwm && BLOOD_CC=clang-19 blood build instantwm.main --release`.
* Instrumentation (temporary, snapshots only) in `instantwm/runtime/runtime.blood`,
  behind `INSTANTWM_PERF=1`: timestamps around `Poll.wait`, every
  `Backend.next_event()`, `handle_event`, `enqueue_animations`+`apply_effects`,
  the layout block, `paint_runtime_bars` and `Backend.flush()`, plus counters for
  emitted SetBorder/Configure/Spawn effects and animation frames. One line per
  loop iteration:
  `PERF t_ms=.. loop poll_us=.. timeout_ms=.. ev=.. next_us=.. handler_us=.. apply_us=.. border=.. conf=.. spawn=.. frames=.. layout_us=.. border2=.. conf2=.. paint_us=.. flush_us=..`
  The same runtime.blood is byte-identical in 6e61843..8b71d22, so the identical
  patch applies to all four; 7407f0a predates the package reorg and got an
  adapted patch of its `instantwm/runtime.blood`.
* One extra C-only instrumentation on 8b71d22 (`INSTANTWM_PERF_PUMP=1`) split
  `pump()` into dispatch / host flush / render (scene vs swap) / client flush.
* X11 harness (`/tmp/opencode/perf/run_x11.sh`): Xvfb :94 1280x800, WM
  `--backend x11`, 3 xterms, then `xdotool` motion storms (200-400 moves each).
* Nested harness (`/tmp/opencode/perf/run_nested.sh`): Xvfb :92 1280x800,
  `weston --backend=x11 --socket=wayland-perf2`, WM `--backend nested`, 3
  `weston-terminal` clients of the nested WM, private `XDG_RUNTIME_DIR` (so the
  WM owns `wayland-0`), same storms (slow moves are 12 ms apart so the host's
  motion coalescing does not swallow them).
* Storm summaries: `python3 /tmp/opencode/perf/analyze.py <wm.err> <tag>`.

Raw logs: `/tmp/opencode/perf/out/{x11-<commit>,nested2-<commit>,nested-pump}/wm.err`.

Note: 7407f0a cannot run the nested backend at all (`instantwm: the Wayland
nested backend is not implemented yet`), so nested numbers cover
6e61843..8b71d22; 7407f0a is measured on X11 only.

## Measurements

### Nested session (3 clients of the nested WM, slow bar sweep, weston rig)

Per-commit totals over the whole run. `next` = time inside
`Backend.next_event()`; `per hover change` = mean of
`next_us + paint_us + flush_us + handler_us + apply_us` for iterations with one
event that repainted the bar.

| commit | bar paints | paint us/paint | flush ms/paint | next total ms | next > 8 ms | per hover change |
|---|---:|---:|---:|---:|---:|---:|
| 6e61843 | 13 | 465 | 15.2 | 380 | 13 | 33.1 ms |
| b1dcee5 | 14 | 444 | 18.0 | 13335* | 15 | 33.2 ms |
| 1c67cfd | 14 | 446 | 15.9 | 468 | 16 | 33.2 ms |
| 8b71d22 | 14 | 467 | 16.0 | 552 | 14 | 33.6 ms |

\* one 12.8 s stall in `next_event()` over a 1210-event backlog dominates;
without it next total is in the same ~0.5 s range as the others. The same
12-13 s stall was reproduced independently on 8b71d22 (12.96 s over 4913
events, with vsync disabled).

Paint time is the full bar raster (snapshot + Xft width of every string + every
cell + present). It is ~1.5 % of the hover cost; the swaps are the rest.

### Where `next_event()` goes (8b71d22, temporary C instrumentation `INSTANTWM_PERF_PUMP=1`, since removed)

871 `pump()` calls took > 1 ms:

| phase | total | max |
|---|---:|---:|
| pump total | 13.36 s | 27.5 ms |
| wl_event_loop_dispatch | 44.8 ms | 1.5 ms |
| wl_display_flush (host) | 0.0 ms | 0 |
| render | 13.29 s | 27.4 ms |
| - render_scene (GL draw) | 0.84 s | 3.8 ms |
| - eglSwapBuffers | 12.44 s | 26.0 ms |
| wl_display_flush_clients | 16 ms | 2.8 ms |

`pump()` is called from `wmwl_poll_event()` (wayland_host.c:7675), i.e. once per
event fetched by the runtime drain loop. The swap is throttled to the parent
compositor's frame rate (~16 ms per swap, occasionally 26 ms).

### X11 session (3 xterms, all motion storms)

| commit | motion events | handler us/ev | paint us/paint | flush us/paint | SetBorder emitted |
|---|---:|---:|---:|---:|---:|
| 7407f0a | 1668 | 8.6 | 212 | 187 | 2 |
| 6e61843 | 1705 | 25.4 | 225 | 54 | 0 |
| b1dcee5 | 1705 | 25.2 | 200 | 35 | 0 |
| 1c67cfd | 1705 | 21.6 | 183 | 48 | 0 |
| 8b71d22 | 1707 | 19.7 | 194 | 53 | 0 |

(The aggregate includes xterm-startup storms; in the settled pure-motion storms
the handler is ~2 us/event. All values are within noise of each other; the
spread is run-to-run jitter on a shared machine.)

The first arrange after the 3 xterms map is the expensive one, and it is the
same on every commit: **12 SetBorder + 6 Configure effects cost 7.2-11.9 ms**
(≈0.4-0.7 ms per effect, i.e. per 3 synchronous X round trips).

### Animation-queue check (X11, tag switch `super+2`, `super+1`)

When a Configure is intercepted, `timeout_ms` drops from 50000 to 16000 and each
frame repaints the bar: 24 frame iterations for two tag switches (paint
156-676 us each on X11). In nested each of those frames also pays a ~16 ms swap,
so one tag switch keeps the loop busy for roughly 2x the 167 ms animation
duration. Hover does **not** engage the queue (`frames=0` in every hover storm).

## Root causes

**(a) SetBorder per window per arrange - real, but not a hover cost.**
`layout_all` emits one SetBorder per window on every arrange
(`instantwm/wm/manage.blood:300-315`, loop at :309; also :211 and :253). In the
X11 backend each SetBorder does `geometry_of` (XGetGeometry round trip) + a
checked Configure (round trip) + a checked border-color change (round trip)
(`instantwm/backend/x11/x11_backend.blood:778-790`, Configure at :774-777,
`geometry_of` at :595-602). Measured ≈0.5 ms each. Plain pointer motion never
sets `dirty_layout` (`Motion` branch `instantwm/runtime/runtime.blood:187-198`
only focuses), so this hits key/button/map/IPC-driven rearranges, not hover.
It *is* hit by hover in Overview mode (`overview_hover_at` ->
`dirty_layout`, runtime.blood:192, :296).

**(b) AnimationQueue - ruled out for hover, relevant for layout changes.**
No frames ran during hover (`frames=0`). Configures from a tag switch animate
for 167 ms at 16 ms frames and repaint the bar per frame (see above).

**(c) Bar snapshot + text widths per motion - real but small.**
`update_bar_hover` rebuilds a snapshot for the hit test on every motion
(`instantwm/runtime/mouse_runtime.blood:610-650`), and every repaint re-measures
every string through `TextMetrics` (`instantwm/ui/bar_runtime.blood:520-537`,
called from :414-440). Measured paint 450-520 us nested, 180-270 us X11.

**(d) Full bar repaint per hover change - real, but raster is not the cost.**
`paint_bars_tray` rebuilds and redraws every monitor's whole bar whenever
`dirty_bar` is set (`instantwm/ui/bar_runtime.blood:594-646`,
`instantwm/runtime/runtime.blood:1024-1027`). The repaint itself is
~0.2-0.5 ms; the 16 ms swap after it is the cost.

**(e) NEW - `next_event()` renders and vsync-waits once per event.**
`wmwl_poll_event` calls `pump()` before popping an event
(`instantwm/wayland_host.c:7675-7681`), and `pump()` ends with
`if (h->dirty) render(h);` (`:7668-7673`). `render()` calls `eglSwapBuffers`
(`:6492-6505`), which blocks on the parent compositor's frame (~16 ms).
Client commits, cursor updates and bar paints keep marking the host dirty, so
in a normal session almost every fetched event first pays a swap. During a
motion burst the drain loop multiplies this by the backlog: measured 12.8 s /
1210 events and 12.96 s / 4913 events. This is the "huge hover latency".

## Launch failures (Enter, start menu)

Captured by putting fake `ins` / `instantstartmenu` / `instantmenu` scripts first
in PATH and logging argv + env (`/tmp/opencode/perf/capture_spawn.sh`,
logs `/tmp/opencode/perf/out/spawn-{x11,nested}/spawn.log`):

| trigger | spawned argv | child env (X11 session) | child env (nested session) |
|---|---|---|---|
| Return (desktop binding, `config_decode.blood:300`; also `super+Return` :243) | `ins launch --terminal` (`wm/actions.blood:84-90`) | `DISPLAY=:95`, no `WAYLAND_DISPLAY` | `DISPLAY` unset, `WAYLAND_DISPLAY=wayland-0` (the WM's own socket) |
| left click on start menu (`runtime/mouse_runtime.blood:328-337`) | `instantstartmenu` | same | same |

Stdio for both is pipes (`stdin_tty=no stdout_tty=no`), from
`std.sys.SpawnOptions.piped()` (`runtime/runtime.blood:140-153`).

What exists on this machine: `ins` (yes, `~/.local/bin/ins`), `fzf`, `xterm`,
`foot`, `kitty`, `weston-terminal`. Missing: `instantstartmenu`, `instantmenu`,
`instantmenu_run`, `instantterminal`, `instantnotify`, `instantlock`,
`instantshutdown`, `rofi`, `dmenu`.

Observed command results:

| command | DISPLAY set (live X) | DISPLAY unset |
|---|---|---|
| `ins launch --terminal` | rc=2, `Error showing menu: Failed to spawn instantmenu` | rc=2, `Error showing menu: fzf exited with status exit status: 2: inappropriate ioctl for device` |
| `ins terminal` (not used by the WM) | opens an X11 (GLFW) terminal; runs until killed | rc=1, `X11: The DISPLAY environment variable is missing` / `GLFW initialization failed` |
| `instantstartmenu` | does not exist (ENOENT) | same |

Classification:

* **Environment**: the instantOS launchers are not installed here;
  `ins terminal` is X11-only; the nested session has no XWayland. `ins launch
  --terminal` opens a *menu*, and its menu backend is instantmenu (X11) or fzf
  (needs a tty) - neither is available to a WM-spawned pipe.
* **WM bug/robustness**: `spawn_child` discards every error
  (`runtime/runtime.blood:140-153`) so all of this is silent; the terminal
  action spawns a menu launcher instead of a terminal; the start menu has no
  fallback when `instantstartmenu` is absent.
* **Not a bug**: the nested child environment. It is applied in
  `child_env_apply` (`wayland_host.c:7513-7526`, called from `wmwl_open`
  :7569) and restored at close (:7528-7536). Note that
  `/proc/<pid>/environ` shows the *initial* environment and does not reflect
  `setenv`/`unsetenv` done later, so it cannot be used to check this; the
  spawned-child capture above is the reliable evidence.

## Recommended minimal fixes (for the next agent)

1. **Nested hover (dominant cost), `wayland_host.c`:**
   - `pump()` (:7668-7673): remove the `if (h->dirty) render(h);` line. Event
     fetching should only dispatch + flush; presentation belongs to
     `wmwl_flush()` (:7641-7647), which already renders.
   - In `render()` (:6492), make the swap non-blocking: `eglSwapInterval(dpy, 0)`
     once after the EGL surface is created (or gate rendering on the parent's
     frame callback / a pending-frame flag so at most one swap is in flight).
   - Expected: `next_us` from ~16 ms to microseconds; hover change from ~33 ms
     to ~16 ms (or ~1 ms with swap interval 0).
2. **X11 border storm, `backend/x11/x11_backend.blood:778-790`:**
   - Skip entirely when `BorderState.get(win) == width`.
   - Drop `geometry_of`; set only the border width
     (`xcb_configure_window` with `XCB_CONFIG_WINDOW_BORDER_WIDTH`, or
     `change_window_attributes`), and only change the border pixel when it
     differs. Avoid `_checked` requests unless an error must be observed.
   - Also dedupe in `wm/manage.blood:309` (emit SetBorder only when the plan's
     border differs from the cached one).
3. **Bar repaint (secondary), `ui/bar_runtime.blood`:**
   - Cache text widths per string instead of re-measuring the whole bar in
     `bar_widths_for_snapshot` (:520-537).
   - In `paint_bars_tray` (:594) repaint only the monitor whose hover changed
     (and only the changed cells), and in `update_bar_hover`
     (`runtime/mouse_runtime.blood:610`) reuse the last painted snapshot/widths
     for hit testing instead of rebuilding them per motion.
4. **Launchers:**
   - `wm/actions.blood:84-90` (`terminal_spawn`): do not spawn the menu
     launcher. With DISPLAY set spawn `ins terminal` (verified: opens a
     terminal); without DISPLAY use a Wayland terminal (`$TERMINAL`, else
     `foot`/`kitty`/`weston-terminal`). Since this function is pure, either
     return a `.ShellSpawn` with a first-available fallback or pass the
     environment decision in from the runtime.
   - `runtime/mouse_runtime.blood:328-337` (`bar_startmenu_press`): fall back
     when `instantstartmenu` is missing (e.g. `ins menu all`), or make the
     binding configurable.
   - `runtime/runtime.blood:140-153` (`spawn_child`): stop discarding failures;
     at minimum `eprintln` the program name, ideally surface it in the bar
     status text so a dead launcher is visible.
   - Do not re-enable DISPLAY for nested children: that would launch apps on
     the parent X server, outside the nested session. Use Wayland-native
     launchers instead.

## Caveats

* Single machine, shared and loaded; sub-millisecond numbers have run-to-run
  jitter. The 16 ms swap and the 12 s backlog stalls are far outside the noise.
* `xdotool` cannot generate XI2 raw-motion events here, so the
  `RawMotion -> pointer_location()` path (X11 backend, one `query_pointer`
  round trip per raw event) was not measured. Worth checking on real hardware.
* The nested rig has weston server-side decorations; pointer coordinates in
  the harness are offset by 40 px (WM content origin).
* Every nested run ends with `blood crash: SIGSEGV addr=0x40` while the harness
  tears the session down (after the last PERF line). Reproduced on all four
  modern commits; it looks like a shutdown-path crash, separate from hover.
  Not investigated further.

## Follow-up: fixes and re-measurement (2026-12-23)

The root causes above are fixed in the working tree (on top of `dac13cf`).
Re-measured on the same nested rig (Xvfb :92, weston 13 over X11, three
weston-terminal clients of the nested WM, private `XDG_RUNTIME_DIR`,
`/tmp/opencode/perf/run_nested.sh`), with the same `INSTANTWM_PERF`
instrumentation applied to both trees
(`/tmp/opencode/perf/instrument-runtime.patch`): **before** = `git archive
HEAD`, **after** = the fixed working tree. Same machine, same session script.

### What changed

1. **Nested presentation** (`wayland_host.c`): `pump()` no longer renders; it
   only dispatches, flushes and leaves the host dirty. Presentation happens
   once per loop tick in `wmwl_flush()`: `eglSwapInterval(display, 0)` for the
   nested host, at most one frame in flight (a `wl_surface_frame` callback
   paces the next swap), and a monotonic half-refresh rate limit as a
   fallback. A skipped frame stays dirty and is presented on the next tick.
   The DRM path's page-flip logic is untouched.
2. **SetBorder** (`backend/x11/x11_backend.blood`): the layer caches the last configured
   geometry per window (`GeoState`, a Copy Cell map) and whether the border
   colour was applied (`BorderState.colored`). A repeat SetBorder is a pure
   comparison (no `XGetGeometry`, no configure, no attribute change); a width
   change costs one configure; the colour is applied exactly once per window.
   `Configure` keeps the cache in sync (including WM drags).
3. **Launchers** (`actions.blood`, `mouse_runtime.blood`, `runtime.blood`):
   the terminal action and the start-menu click now run a candidate chain in
   `sh` (first one on PATH wins) instead of one hardcoded menu binary.
   `$TERMINAL` first (when its program exists), then instantterminal, then
   X11 or Wayland-native terminals depending on `$DISPLAY`; the start menu
   tries instantstartmenu, `ins launch`, then native menus. Spawn failures
   are written to the WM's stderr instead of being swallowed, and shell
   snippets run with stderr inherited so their "nothing found" line is
   visible.
4. **Bar widths** (`bar_runtime.blood`): measuring a snapshot reuses the
   widths cached by the previous paint of that monitor (hover changes colours,
   not text), so a hover repaint does no font work.

### Nested results (same storm script, full run)

| metric | before | after |
|---|---:|---:|
| per hover change (next+paint+flush+handler+apply) | 33.4 ms | **0.3 ms** |
| next_us per event | 10,519 us | **39 us** |
| next total over the run | 13,096 ms | **123 ms** |
| iterations with next > 8 ms | 14 | **0** |
| worst single `next_event()` | 12,670,435 us (1225 events) | **1,985 us** (6 events) |
| paint us per paint | 429 | 288 |
| flush ms per paint | 15.4 | 0.1 |
| bar paints | 14 | 2,305 |

The 12.7 s backlog stall is gone: the event drain no longer swaps, so a burst
is drained in microseconds (`next_us` for 1225 events was 12.7 s, now the
whole run spends 123 ms in `next_event()` across 3,000+ events). Bar paints
go up because events are no longer batched behind a vsync wait - each paint
is cheap (288 us) and only runs when the hover actually changed. Presentation
still waits on the parent compositor inside `wmwl_flush()` (835 waits
totalling ~5 s over the 15 s run, ~56 frames/s), but that wait is off the
event path and happens at most once per frame instead of once per event.

Reproduce:

```sh
# before: a clean HEAD tree, after: the working tree
/tmp/opencode/perf/run_nested.sh <pkg-dir> <tag> INSTANTWM_PERF=1
python3 /tmp/opencode/perf/summarize.py /tmp/opencode/perf/out/<tag>/wm.err
```
