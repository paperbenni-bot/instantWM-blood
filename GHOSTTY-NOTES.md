# GHOSTTY-NOTES: why Ghostty freezes in the nested instantWM session

Investigation only (no source edits). Date: 2026-12-23, ~20:34-20:56 UTC.
Another agent was editing the Wayland host while this ran; line numbers are
point-in-time anchors, function names are authoritative.

Binary under test: `instantwm/instantwm`, the build present at 20:26 UTC (before
the `attach reuse` fix landed in the tree). Control and post-fix runs are marked.
Ghostty 1.3.1 (GTK4, OpenGL via llvmpipe), weston 13.0.0, Blood 0.0.20.

## Verdict in one line

Ghostty's UI freezes because instantWM sends `wl_buffer.release` only **once per
wl_buffer**, not once per commit: when GTK4/Mesa re-attaches the buffer that is
already current, `surface_attach_req()` takes its same-buffer fast path without
re-arming `busy`, so `render()`'s release loop never releases it again. Mesa's
Wayland EGL backend then blocks the ghostty main thread in
`wl_display_dispatch_queue()` waiting for that release, so no further Wayland
event is ever dispatched - keys, clicks and configures all pile up unread but
read into the queue.

The fix (`nb->busy = 1` in the fast path) is already in the working tree
(uncommitted at the time of writing, `wayland_surface.c` around line 283, with
the comment "the ghostty freeze"); a binary built with it delivers keys
normally (verified below).

## Reproduction rig

```sh
mkdir -p /tmp/opencode/ghostty-rig/run /tmp/opencode/ghostty-rig/logs
chmod 700 /tmp/opencode/ghostty-rig/run
Xvfb :88 -screen 0 1600x900x24 &
export XDG_RUNTIME_DIR=/tmp/opencode/ghostty-rig/run
DISPLAY=:88 weston --backend=x11 --socket=wayland-parent --width=1280 --height=800 &
WAYLAND_DISPLAY=wayland-parent DISPLAY=:88 INSTANTWM_NESTED_DEBUG=1 \
    /home/benjamin/stuff/instantWM-blood/instantwm/instantwm --backend nested &
# the WM's socket is the first free wayland-N in $XDG_RUNTIME_DIR (wayland-0 here)
WAYLAND_DISPLAY=wayland-0 env -u DISPLAY WAYLAND_DEBUG=1 ghostty 2> ghostty.trace &
# one click to focus, then one key:
DISPLAY=:88 xdotool mousemove 600 300 click 1
DISPLAY=:88 xdotool type q
# resize the host window:
DISPLAY=:88 xdotool search --onlyvisible --class weston windowsize %@ 1200 700
```

Ghostty is up and mapped in the nested session; the WM log shows the map,
`kbd focus (nil) -> surface`, and the `key press` from the parent.

## Evidence

### 1. Ghostty's own WAYLAND_DEBUG trace: buffer released once, re-attached, never released again

From `ghostty.trace` (ghostty's toplevel is `wl_surface@33`, its one shm buffer
per frame is `wl_buffer@55`):

```
[ 704957.103] wl_callback@57.done(10)          # previous sync
[ 704957.271] wl_buffer@55.release()            # the ONLY release of buffer 55
[ 704971.566]  -> wl_surface@33.frame(new id wl_callback@57)
[ 704971.712]  -> wp_presentation@18.feedback(wl_surface@33, new id wp_presentation_feedback@50)
[ 704971.872]  -> wl_surface@33.attach(wl_buffer@55, 0, 0)   # same buffer again
[ 704971.908]  -> wl_surface@33.damage_buffer(0, 0, 1280, 687)
[ 704980.453]  -> wl_surface@33.commit()
[ 704980.689]  -> wl_display@1.sync(new id wl_callback@56)
[ 704994.852] wl_callback@57.done(1150202781)   # frame callback answered
[ 704994.904] wp_presentation_feedback@50.presented(...)
[ 705556.594] wl_callback@56.done(10)           # sync answered ... and then nothing
```

After the re-attach + commit of `wl_buffer@55`, no second
`wl_buffer@55.release()` ever arrives. Nothing else is logged afterwards: the
next `wl_keyboard.key`, `wl_pointer.button`, `wl_pointer.motion`,
`xdg_toplevel.configure` (from the host resize) are all missing from the trace.

Earlier buffers (`47`, `51`, `52`) each got exactly one release and were then
replaced by a freshly created buffer, so the pool lasted four frames; the first
**reuse** of an already-released buffer is the one that deadlocks.

### 2. Host-side syscall trace: the key is sent, then the host stops talking to ghostty - but keeps presenting to weston

WM run under `strace -tt -f -y -s 4096 -e trace=sendmsg` (started as a child, so
tracing is allowed; `ptrace_scope=1` forbids attaching to the pre-existing WM).

Sends on the ghostty connection (`socket:[247820976]`, ghostty fd 5 =
`socket:[247818870]`):

```
20:45:02.990217 fd18 ... 64 bytes   # wl_pointer button press/release + frame
20:45:03.400108 fd18 ... 24 bytes   # wl_keyboard.key press   (key=16 'q')
20:45:03.402411 fd18 ... 24 bytes   # wl_keyboard.key release
# ... no further sendmsg on this socket
```

Ghostty read both key events (same trace, recvmsg on fd 5):

```
20:45:03.402111 recvmsg(5<socket:[247818870]>, ... "\20\0\0\0\3\0\30\0\20\0\0\0..." = 24   # wl_keyboard.key press
20:45:03.402523 recvmsg(5<socket:[247818870]>, ... = 24                                        # release
```

but never dispatched them (evidence 1: no `wl_keyboard@16.key` in the trace),
and the connection showed `Recv-Q 0` afterwards.

Meanwhile, on the parent connection (weston), the same WM kept sending: 33238
`sendmsg` calls after 20:45:04 (about 60/s of surface state for the host
window). The host event loop is *not* blocked.

### 3. Ghostty main-thread stack at the stall (gdb, ghostty started under gdb)

`Thread 1 (Thread ... "ghostty")`:

```
#0  __GI___poll (fds=..., nfds=1, timeout=-1)   at ../sysdeps/unix/sysv/linux/poll.c:29
#1  wl_display_dispatch_queue ()               at libwayland-client.so.0
#2  ??? ()                                    at libEGL_mesa.so.0
#3  ??? ()                                    at libEGL_mesa.so.0
#4..8 ??? ()                                  at libgallium-25.2.8-...so
#9  driBindContext ()                         at libgallium-25.2.8-...so
#10 ??? ()                                    at libEGL_mesa.so.0
#11 ??? ()                                    at libEGL_mesa.so.0
(More stack frames follow...)
```

The main thread is inside Mesa's EGL (`eglMakeCurrent` path) blocked in
`wl_display_dispatch_queue()` with an infinite poll. Mesa dispatches on its
private `wl_event_queue`; the key/configure events are on the default queue, so
they are read from the socket but not dispatched, and the wait for the missing
buffer release never returns.

A gdb breakpoint trace over `wl_display_read_events` /
`wl_display_dispatch_pending` (driven through a gdb FIFO, GTK's event source)
shows the normal `READ -> DISPATCH_PENDING` pairs stop completely right after
the click that triggers the frozen frame.

### 4. Controls

* Same ghostty directly under weston (no instantWM): the key arrives and is
  handled - `wl_keyboard@16.key(...)` appears in the trace, the terminal
  echoes the character.
* Same ghostty under instantWM with a binary built from the tree containing
  the `nb->busy = 1` re-arm: the key arrives -
  `grep -c "wl_keyboard.*key(" ghostty4-trace.log` = 3, trace grows from 746
  to 848 lines, WM log alternates
  `buffer release -> attach reuse -> frame callback done -> buffer release`.

## Answers to the four questions

1. **Does the host stop sending something?** Yes, exactly one thing:
   `wl_buffer.release` for a re-attached buffer. Not missing:
   * frame callbacks: `wl_callback.done` and `wp_presentation_feedback.presented`
     are delivered for every committed frame (trace above);
   * keyboard enter: `wl_keyboard@16.enter(...)` is sent when the window maps;
   * key events themselves: the host sends `wl_keyboard.key` (strace above) -
     the client reads but never dispatches them;
   * fifo/commit-timing barrier releases, dmabuf/syncobj acquire points: not
     involved in this run. Ghostty binds none of `wp_fifo_manager_v1`,
     `wp_commit_timing_manager_v1`, `wp_linux_drm_syncobj_manager_v1` here; it
     uses wl_shm + llvmpipe. No commit is held ("blocked commit") in this run.
2. **Does the host event loop block while a client waits?** No. The WM main
   thread was sampled in `ep_poll` (and keeps exchanging 60 Hz of surface
   state with weston); `eglSwapInterval(egl_display, 0)` is set for the nested
   host, and no synchronous roundtrip runs in the steady state. What is real is
   the opposite problem: the WM burns >100% CPU (`llvmpipe` worker threads)
   because every parent frame callback marks the host dirty and triggers a full
   scene re-render + swap, which also makes `wl_display.sync` round trips take
   ~0.5 s (565 ms and 576 ms in the trace above). That is a latency/CPU issue,
   not the freeze.
3. **Is it specific to ghostty's protocols?** Not to fifo/commit-timing/syncobj.
   It is a core wl_buffer bookkeeping bug that any single-buffered client
   (GTK4, ghostty) hits on its first buffer reuse: the release token is one-shot
   per buffer instead of one per commit. Ghostty is just the client whose
   swapchain waits for that release in `eglMakeCurrent`, so its whole main loop
   freezes in a nested dispatch.
4. **On resize, does the host configure toplevels and wait for ack while
   blocking rendering?** The host sends `xdg_toplevel.configure` on layout
   changes and handles `xdg_surface.ack_configure` without blocking
   (`srv_xdg_surface_ack_configure` in `wayland_xdg.c` only sets
   `s->configured = 1`; no wait loop, no rendering block). The freeze seen
   after a resize is the same buffer-release deadlock: a resize makes ghostty
    reconcile its swapchain and reuse a buffer, and the client is already stuck
   in Mesa by then, so it does not even ack.

## Ranked root causes

1. **(Confirmed, cause of the freeze)** `surface_attach_req()` in
   `instantwm/wayland_surface.c`: the same-buffer fast path
   (`if (nb != NULL && s->buffer == nb)`) sets `attach_pending` and returns
   without setting `nb->busy = 1`. `buffer_send_release()` in
   `instantwm/wayland_render.c` only sends a release when `busy`, and
   `render()`'s loop only releases `attached_to->buffer == b`, so the second and
   later uses of a wl_buffer never get a release. The client's Mesa EGL blocks
   in `wl_display_dispatch_queue()` (evidence 3).
2. **(Latent, same area)** The one-release-token model in `render()`
   (`wayland_render.c`, the `wl_list_for_each_safe(b, btmp, &h->buffers, ...)`
   loop) releases only the buffer that is still attached at present time; any
   release owed for `held_prev`/`pending_buffer` depends on the attach and
   held-commit paths, so a missed token anywhere wedges a client. A held commit
   of a single-buffered re-attach also temporarily sets `s->buffer = NULL`
   (see below).
3. **(Latent)** `surface_commit_req()` (`wayland_surface.c`), the `ext_hold`
   branch: when the fast path was taken, `held_prev` is NULL, so
   `s->buffer = s->held_prev` leaves the surface with no buffer (and 1x1 size)
   until the commit is released - a single-buffered client using fifo would
   blink for a frame.
4. **(Perf, not the freeze)** `host_fd_cb()` (`wayland_hostwin.c`) calls
   `mark_dirty()` for every parent event, so the 60 Hz parent frame callback
   makes the WM re-render and swap the whole scene continuously on llvmpipe
   (>100% CPU measured, ~0.5 s sync round trips in the client trace).

## Minimal fixes (file + function level)

1. `instantwm/wayland_surface.c`, `surface_attach_req()`, same-buffer fast
   path: before `return`, re-arm the release token:
   ```c
   nb->busy = 1;          /* (attached_to is already s) */
   ```
   This is exactly what the working tree now contains (with the comment "the
   ghostty freeze"); a binary built with it was verified to deliver keys.
2. Optional hardening in `instantwm/wayland_render.c`, `render()`: release
   every busy buffer whose `attached_to != NULL` (not just the one still
   current), or better, make the release token per-commit instead of a single
   `busy` bit on `WmwlBuffer`.
3. Optional, for the held-commit blink: in `surface_commit_req()`'s
   `ext_hold` branch, only restore `s->buffer = s->held_prev` when
   `held_prev != NULL`; otherwise keep the current buffer and just record
   `pending_buffer = nb`.
4. Perf (independent): drop the unconditional `mark_dirty()` in
   `host_fd_cb()` (only mark dirty on configure/size/seat-relevant events and
   on actual client commits), or rely on the existing frame pacing instead of
   rendering on every parent callback.

## Other observations while tracing

* `wl_display.delete_id` events occasionally appear *before* the matching
  callback `done` in the ghostty trace (e.g. `delete_id(56)` at 704982 vs
  `wl_callback@56.done` at 705556). Object ids get recycled fast; worth a look
  if callback accounting is ever touched.
* The WM's `sync` round trip to clients took 565-576 ms in this run (0.5 s of
  client-visible latency per commit), consistent with the CPU burn in cause 4.
* `buffer_resource_destroy()` frees the `WmwlBuffer` and clears surface
  references immediately even when the surface is still displaying it, so a
  client that destroys a released-but-still-attached buffer makes the window
  content vanish. Not the freeze, but the same "keep it attached after
  release" policy in `buffer_send_release()`.

## Raw logs

`/tmp/opencode/ghostty-rig/` and `/tmp/opencode/ghostty-rig2/`:
`logs/ghostty3-trace.log` (stalled client), `logs/ghostty3.strace` (client
recvmsg), `logs/wm3.log` (WM sendmsg with timestamps),
`logs/gdb-fifo.log` (stall stacks), `logs/ghostty-weston-trace.log` (control),
`logs/ghostty4-trace.log` (post-fix).
