# KITTY-EGL-NOTES: kitty EGL init failure in the nested Wayland backend

Investigation date: 2026-12-24. Branch `wt/kittyegl` off `c001aa4` (Blood 0.0.22).

## Symptom

Inside the nested instantWM session a GUI client (kitty, GLFW on Wayland)
exits almost immediately after its window appears (or never maps), with:

```
error in client communication (pid 6500)
[0.113] [glfw error 65542]: EGL: Failed to initialize EGL: EGL is not or could not be initialized display_present: 1 egl_platform_present: 1
Traceback ... create_os_window ... OSError: Failed to create GLFWwindow ...
```

`display_present: 1 egl_platform_present: 1` comes from kitty's
`gpu/opengl/egl.c`: `eglGetPlatformDisplayEXT(EGL_PLATFORM_WAYLAND_KHR,
wl_display, ...)` succeeded, then `eglInitialize` failed with
`EGL_NOT_INITIALIZED`.

## Root cause (primary): cross-client `zwp_text_input_v3.leave` kills clients

1. A `wl_surface` without a role keeps `WmwlSurface.id == 0` until a role
   assignment (`xdg_surface.get_toplevel/get_popup`, layer surface, lock
   surface) allocates `next_win++`. Roleless surfaces (cursor/scratch surfaces
   from Xwayland, kitty, etc.) therefore all have id 0.
2. `TiRes.entered_id` used 0 as the "no text input focus" sentinel.
3. When *any* roleless surface was destroyed, `surface_resource_destroy()` ->
   `surface_focus_leave()` -> `text_input_surface_gone(h, s)` matched
   `ti->entered_id == s->id` (both 0) for every text input client that was not
   currently entered, and called
   `zwp_text_input_v3_send_leave(ti->resource, s->resource)` with the dead
   surface belonging to the *destroying* client.
4. libwayland-server's `verify_objects()` rejects an event that carries another
   client's object: it logs

   ```
   compositor bug: The compositor tried to use an object from one client in a 'zwp_text_input_v3.leave' for a different client.
   ```

   sets `client->error = 1` on the text-input client (kitty), and on kitty's
   next request destroys its connection with
   `error in client communication (pid <kitty pid>)`.
5. kitty's next request is Mesa's EGL initialization (a `wl_registry` +
   `wl_display.sync` round-trip for the software/hardware EGL fallback). The
   connection is closed before the sync is answered, `wl_display_roundtrip`
   returns -1, Mesa returns `EGL_NOT_INITIALIZED`, and kitty exits.

This also explains why the bug looked GPU/connection dependent:

- `env -u DISPLAY WAYLAND_DISPLAY=inner kitty` on the dev machine did not
  start Xwayland; nothing destroyed a roleless surface during startup, so the
  client survived.
- With `DISPLAY=:0` (inner XWayland, as children get), Mesa's Zink/Vulkan
  fallback connects to X11 (`libVkLayer_MESA_device_select`), Xwayland starts
  and creates its roleless Wayland surface; when Xwayland dies/restarts the
  surface is destroyed and kills connected kitty clients.
- Any other roleless surface destroy (cursor surface, subsurface, tooltip,
  another client exiting) has the same effect while kitty has a text-input
  object.

### Reproduction and evidence

Deterministic local reproduction with the nested rig (`Xvfb` + `weston
--backend=x11` + nested `instantwm`): start kitty on the inner Wayland socket,
then have a second client create and destroy a roleless `wl_surface`.

- Old code WM log:
  ```
  create_surface client=0x... id=3
  compositor bug: The compositor tried to use an object from one client in a 'zwp_text_input_v3.leave' for a different client.
  surface destroy id=0 role=0
  error in client communication (pid ...)
  ```
- Old code kitty stderr:
  ```
  [glfw error 65542]: EGL: Failed to initialize EGL: EGL is not or could not be initialized
  ValueError: Failed to create GLFWwindow
  ```
- New native regression test `wayland text-input leave never crosses clients
  on roleless surface destroy` fails on old `wayland_text_input.c` with exactly
  those lines and passes with the fix.

### Fix

`wayland_text_input.c` now tracks the entered surface by pointer
(`TiRes.entered`, `WmwlSurface *`) instead of a numeric id, only sends
enter/leave with a surface owned by the same `wl_client` (`ti_send_leave`
checks `wl_resource_get_client`), and `text_input_surface_gone` only acts on
the exact entered surface. No roleless-surface id sentinel remains.

## Secondary bug: Xwayland `-displayfd` partial-read race

Xwayland's `NotifyParentProcess()` (`os/connection.c`) writes the display
number and the trailing newline with **two separate `write()` calls**. The
nested WM's `xwl_displayfd_cb` read once, parsed the digits, immediately
removed the source and closed the read end. If the WM was scheduled between
the two writes, Xwayland's newline write failed and the X server died with:

```
(EE) Fatal server error:
(EE) Cannot write display number to fd 29
```

The WM then restarted Xwayland on the next X11 connection (repeated xkbcomp
startup logs), and each dead Xwayland destroyed its roleless Wayland surface,
feeding the primary bug above. `xwl_displayfd_cb` now accumulates bytes into
`Xwl.displayfd_buf` until a newline (or EOF with buffered digits) before
closing the pipe and connecting the XWM. Test hook
`wmwl_test_xwayland_displayfd_chunks` drives the split `"0"` + `"\n"` sequence
and the native test checks it.

## dmabuf feedback v4 path findings

On the dev machine `/dev/dri/card0` is openable (only `renderD128` is not), so
`dmabuf_main_device` is not zero: the headless/nested host actually advertised
`zwp_linux_dmabuf_v1` v4 and sent a real feedback object (`format_table` 432
bytes = 27 entries, `main_device(array[8])`, one tranche). Mesa opened
`/dev/dri/renderD128` (mapped from the card0 dev_t), hit EACCES and fell back
through Zink to llvmpipe. So the v4 feedback path **was** being exercised
locally; the failure was the killed Wayland connection, not EGL hardware
fallback.

The wire encoding was checked against the protocol spec and Smithay
(`DmabufFeedbackBuilder`): 16-byte table entries (u32 fourcc, 4-byte zero
padding, u64 modifier native endian), `dev_t` in a native-endian array,
`tranche_target_device == main_device`, `tranche_flags = 0`, `tranche_formats`
u16 indices into the table. No encoding mismatch was found; the test hooks
`wmwl_test_dmabuf_encode_entry` / `wmwl_test_dmabuf_encode_device` lock the
layout down and `wmwl_test_dmabuf` now validates every event field, table
entry, duplicate/coverage rule against the host's probed table.

Hardening landed along with the tests:

- `dmabuf_egl_device` checks the EGL device's `EGL_EXT_device_drm*` extension
  before querying a node path (Mesa fills `EGL_DEVICE_EXT` even for llvmpipe,
  where it is not a DRM device) and prefers `EGL_DRM_RENDER_NODE_FILE_EXT`.
- `dmabuf_node_device` validates candidate nodes with
  `drmGetDeviceFromDevId` + character-device check (rejecting regular files /
  `/dev/null`); `syncobj_init` validates the opened fd with `drmGetVersion`.

## Verification

- Nested repro (kitty + roleless surface destroy): kitty stays alive; no
  "compositor bug"/"error in client communication" in the WM log.
- Pinned-CPU nested rig X11 client against inner Xwayland (`xdpyinfo`,
  `xprop`): Xwayland starts once, no displayfd fatal error, X11 works.
- New native tests (all pass):
  - `wayland text-input leave never crosses clients on roleless surface destroy`
  - `wayland dmabuf feedback wire encoding matches the protocol layout`
  - `wayland real EGL client initializes against the host display`
    (child process runs real Mesa `eglInitialize` on `EGL_PLATFORM_WAYLAND_KHR`
    against the host display while the parent services the server loop)
  - `xwayland displayfd accumulator waits for the newline write`
  - strengthened `wayland linux-dmabuf feedback and params`.
- `blood check`, full VM (`picked=1121 executed=776 refused=345`, 0 failures),
  full native under Xvfb (`picked=1121 executed=1109 refused=12`, 0 failures,
  exit 2), release build all pass after the changes.

## Non-issues verified

- Wayland global/version set seen by kitty was complete for its Wayland GLFW
  (compositor v4, shm v1, seat v9, output v4, xdg_wm_base v2, layer shell,
  dmabuf v4/3, presentation, viewporter, fractional-scale, cursor-shape,
  xdg-decoration, activation, single-pixel, alpha/content-type/fifo/
  commit-timing/tearing, text-input-v3, ...). The nested host intentionally
  does not advertise `wl_drm` (the v4 feedback/v3 format fallback covers it).
- The repeated `error in client communication (pid N)` lines in the user log
  are libwayland-server's message when the **WM** destroys a client connection
  (`wayland-server.c:453`, `destroy_client_with_error`), not kitty's own
  single-instance/daemon retrying; they were the server-side half of the
  text-input kill. Nothing in the child spawn/env path was killing kitty.
