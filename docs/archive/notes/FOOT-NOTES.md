# FOOT-NOTES: why foot's window is invisible in the nested Wayland session

Investigation only (no source edits). Date: 2026-12-23. Binary built from
`instantwm/wayland_host.c` sha256 `60ba9d77…` (15:28 UTC), later re-checked
against `803d01c3…` (15:43 UTC) while another agent was editing the file.
Line numbers below were re-verified at 15:43 UTC; the file is under active
edit, so treat them as points-in-time anchors and prefer function names.

## Verdict in one line

foot completes the whole xdg-shell handshake (toplevel, configure, ack,
wl_shm buffer, commit) and the WM even draws its quad, but the quad is
**fully transparent**: `WmwlBuffer` stores no `wl_shm_pool` offset, so
`buffer_texture()` uploads from the pool base while foot's real pixels live
at offset 134217728. With `GL_BLEND`/`SRC_ALPHA` enabled, alpha 0 draws
nothing. The title still appears in the bar because that is WM-side
`xdg_toplevel.set_title` bookkeeping, independent of rendering.

## Reproduction

Rig as given (the pre-existing weston on :88 was reused):

```sh
cd /home/benjamin/stuff/instantWM-blood
BLOOD_CC=clang-19 blood build instantwm.main --release -o /tmp/opencode/iwm-inv/instantwm

# nested host (parent weston already on :88, socket wayland-parent)
env DISPLAY=:88 WAYLAND_DISPLAY=wayland-parent XDG_RUNTIME_DIR=/run/user/1001 \
    INSTANTWM_NESTED_DEBUG=1 INSTANTWM_AUTOSTART=0 \
    /tmp/opencode/iwm-inv/instantwm --backend nested

# the WM's own socket is the first free wayland-N in $XDG_RUNTIME_DIR
env XDG_RUNTIME_DIR=/run/user/1001 WAYLAND_DISPLAY=wayland-0 WAYLAND_DEBUG=1 \
    foot -a foottest 2> foot.trace
```

Because the pre-existing weston on :88 produced 1-bit-per-channel dithered
X pixmaps (screenshots unusable), the pixel/GL part was repeated on a fresh
rig: `Xvfb :87`, `weston --backend=x11 --socket=wayland-inv`, WM on
`wayland-1`. A throwaway `LD_PRELOAD` shim (`/tmp/opencode/iwm-inv/hook.c`)
logged `glTexImage2D`/`glDrawArrays` with pixel statistics; the WM was
restarted with it. This never touches the source tree.

## 1. foot's handshake: no stall

From `foot.trace` (excerpt, timestamps trimmed):

```
-> xdg_wm_base@9.get_xdg_surface(new id xdg_surface@18, wl_surface@3)
-> xdg_surface@18.get_toplevel(new id xdg_toplevel@19)
-> xdg_toplevel@19.set_app_id("foot")
-> wl_surface@3.commit()                              # first, buffer-less commit
...
xdg_toplevel@19.configure(1, 1, array[0])
xdg_surface@18.configure(1)
-> xdg_surface@18.ack_configure(1)
-> xdg_surface@18.set_window_geometry(0, -26, 28, 45)
xdg_toplevel@19.configure(1280, 687, array[0])
xdg_surface@18.configure(2)
-> xdg_surface@18.ack_configure(2)
-> xdg_toplevel@19.set_min_size(28, 45)
-> xdg_surface@18.set_window_geometry(0, -26, 1280, 687)
xdg_toplevel@19.configure(1280, 687, array[4])        # array[4] = ACTIVATED
xdg_surface@18.configure(3)
-> xdg_surface@18.ack_configure(3)
-> wl_surface@3.commit()
...
-> wl_shm_pool@47.create_buffer(new id wl_buffer@48, 134217728, 1280, 661, 5120, 0)
-> wl_surface@3.attach(wl_buffer@48, 0, 0)
-> wl_surface@3.commit()
wl_surface@3.enter(wl_output@8)                       # host accepted the buffer
wl_buffer@38.release()
```

So: xdg_toplevel yes, configure yes (size and ACTIVATED state), ack yes,
buffer yes, commit yes. `wl_surface.enter` is sent by
`surface_commit_req` only once `wm_mapped && buffer != NULL`, so the host-side
map path also ran. foot is not waiting for anything.

## 2. Buffer type, format, stride

* All foot buffers are **wl_shm**, format 0 = `ARGB8888` (the 1x1 initial
  buffer uses 1 = `XRGB8888`).
* Main content buffer: `1280x661, stride 5120` (= 1280*4), pool offset
  **134217728** inside a 512 MiB pool.
* CSD/titlebar/side buffers: `1280x26` (stride 5120), `1290x5` (5160),
  `5x687` (20), `26x26` (104) at offsets 133120, 146860, 160600, 186400,
  212200, 214904, 217608.
* No dmabuf: the host advertises no `zwp_linux_dmabuf_v1` global and foot
  never creates one. The registry globals visible to foot were:

```
wl_compositor 4, wl_subcompositor 1, wl_shm 1, wl_seat 5, wl_output 4,
xdg_wm_base 2, zwlr_layer_shell_v1 1, wl_data_device_manager 3,
zwp_primary_selection_device_manager_v1 1, zwp_idle_inhibit_manager_v1 1,
ext_idle_notifier_v1 1, ext_session_lock_manager_v1 1,
zwlr_screencopy_manager_v1 3
```

`wl_shm` advertises only ARGB8888 and XRGB8888, which is enough for foot.
So dmabuf is not the issue; foot correctly uses the wl_shm fallback.

## 3. Scene entry and geometry

Via the WM's IPC socket (`/tmp/instantwm-1001.sock`, `Window.List`), foot is
a managed tiled client; in a second instrumented run the GL log shows its
quad is really drawn:

```
glTexImage2D 1280x661 ...            # foot toplevel
    base ptr=...  nonzero=0 alpha_nonzero=0 fnv=e2adedc5
    base+134217728 ptr=... nonzero=3384320 alpha_nonzero=846080 fnv=0a247abd
glDrawArrays mode=0x4 count=6 scissor=1 box=0,0,1280,687   # glScissor args:
                                                          # x=0, y=720-(33+687)=0, 1280x687
```

So the tile is at **(0,33), 1280x687** (below the 33 px bar), non-zero size,
on screen. At the pool base every byte is zero; at +134217728 the alpha
channel is non-zero for **846080 = 1280*661** pixels, i.e. exactly every
pixel of foot's real buffer.

Known-working comparison in the same session, `weston-simple-shm` (also
xdg-shell, also wl_shm, but buffer offset 0):

```
glTexImage2D 1280x687 ...
    base ptr=... bytes=3517440 nonzero=3494404 alpha_nonzero=862658 fnv=7967004d
```

It renders visibly. `weston-terminal` (offset 0) likewise. So the scene,
stack, configure and draw paths work for offset-0 clients; only buffers with
a non-zero pool offset are lost.

## 4. Warnings vs. implemented globals

Every warning foot printed maps to a global the host does not advertise:

| foot warning | missing global | implemented by host? |
|---|---|---|
| `no XDG activation support; bell.urgent will fall back to coloring the window margins red` | `xdg_activation_v1` | no |
| `fractional scaling not available` | `wp_fractional_scale_manager_v1` (+ `wp_viewporter`) | no |
| `no server-side cursors available, falling back to client-side cursors` | `wp_cursor_shape_manager_v1` | no |
| `text input interface not implemented by compositor; IME will be disabled` | `zwp_text_input_manager_v3` | no |
| `no decoration manager available - using CSDs unconditionally` | `zxdg_decoration_manager_v1` | no |
| (no warning in foot 1.16.2, but requested in the task) | `xdg_toplevel_icon_v1` | no |

None of these is the cause of invisibility: foot degrades gracefully and
still maps. They matter because the missing decoration manager forces foot
into CSD (subsurfaces), which is where the second rendering bug below bites.

## 5. Pixel/visibility checks

* Screenshot of the nested output (`import -window root` on :87, correct
  colors), with foot alive: the 1280x687 scene area was **879304 px of
  exactly (23,26,33)** (the `glClearColor(0.09,0.10,0.13)` background) plus
  30 white and 26 black px (cursor). Not one foot pixel.
  The bar strip was (30,30,46) = `#1e1e2e` with the title text.
* Not zero-size, not offscreen, not obscured: geometry (0,33,1280,687) fits
  the 1280x720 host; the bar covers only y<33.
* The border around the tile is also invisible: `draw_solid` is called with
  `border_argb`, and `wmwl_set_border` overwrites the surface's opaque
  default `0xFF89B4FA` with the Blood constant `0x89B4FA` (alpha byte 0).
  With blending on, the 3 px border draws nothing.

## Root causes, ranked

1. **wm_shm pool offset is dropped (WM bug, primary).**
   `shm_pool_create_buffer` validates `offset` but never stores it;
   `struct WmwlBuffer` has no offset field; `buffer_texture` uploads from
   `b->pool->data`. foot's main buffer at +134217728 is therefore uploaded
   as an all-zero, alpha-0 texture and blended away. Same for all its CSD
   buffers (small offsets). This is the whole "mapped but never visible".
2. **Subsurface quads are clipped to 1x1 (WM bug, secondary).**
   `compositor_create_surface` initializes `sw = sh = 1`, and only
   toplevel/layer/popup roles ever update them. `draw_surface_quad` uses
   `sw/sh` as the clip for every surface, including `WM_ROLE_SUBSURFACE`,
   so foot's CSD subsurfaces draw with scissor boxes like `(-5,25,1,1)`
   even though their buffers are 1290x5 / 5x687. Even with fix 1, foot's
   titlebar/borders would stay almost invisible.
3. **Border alpha 0 (WM bug, cosmetic).** `WL_BORDER_PIXEL = 0x89B4FAu32`
   in `backend/wayland/wayland_backend.blood` has no alpha byte; `wmwl_set_border`
   stores it verbatim, overriding the opaque default.
4. **`xdg_surface.set_window_geometry` ignored (WM gap).** foot sends
   `(0,-26,1280,687)`; the comment in `srv_xdg_surface_set_window_geometry`
   acknowledges it. With working CSD this would misplace the frame.
5. **Input leave marshalled with a NULL surface (WM bug, robustness).**
   `wm87.log` contains twice:
   `error marshalling arguments for leave (signature uo): null value passed for arg 1`.
   A focused surface's `resource` was destroyed before focus was cleared;
   `keyboard_focus_update`/`pointer_focus_update` then send leave with NULL.
6. **IPC reports `protocol: "X11"` for Wayland clients (minor).**
   `wmwl_props_to_window_props` never sets `p.protocol`; Wayland clients
   should report `Wayland`/`XWayland`.
7. **Configure storms (benign but noisy).** The layout animation sends a
   configure per animation step (dozens per window, e.g. 1280→634 in ~1.5 s)
   plus one per focus/state change. foot copes; it is wasted traffic.

Not a bug and not foot's fault: foot's expectations are all optional
feature probes. It does exactly what xdg-shell requires.

## Minimal fixes (file + function)

In `instantwm/wayland_host.c` (line numbers at 15:43 UTC):

1. `struct WmwlBuffer` (line 2566): add `int32_t offset;`
2. `shm_pool_create_buffer` (line 3218): `b->offset = offset;`
3. `buffer_texture` (line 6527): `const uint8_t *base = (const uint8_t *)b->pool->data + b->offset;`
   (both the fast `stride == w*4` path and the repacking path).
4. `screencopy_copy_common` (line 6213): `uint8_t *dst = (uint8_t *)b->pool->data + b->offset;`
   (defensive; screencopy clients normally use offset 0).
5. `draw_surface_quad` (line 6557) / `compositor_create_surface`
   (line 3948): don't clip subsurfaces by the WM rect; e.g.
   `int is_toplevel = s->role == WM_ROLE_TOPLEVEL || s->role == WM_ROLE_LAYER || s->role == WM_ROLE_POPUP;`
   `cw = is_toplevel && s->sw > 0 ? s->sw : w;` (same for `ch`), or set
   `sw/sh` from the buffer in `surface_attach_req` for `WM_ROLE_SUBSURFACE`.
6. `backend/wayland/wayland_backend.blood:28`: `WL_BORDER_PIXEL = 0xFF89B4FAu32`
   (or force `argb |= 0xFF000000` in `wmwl_set_border`, line 9362).
7. `keyboard_focus_update` (line 3428) / `pointer_focus_update`
   (line 3486): skip the send when `focused->resource == NULL`, and clear
   `h->focused`/`k->focused`/`p->focused` in the surface resource destroy
   path (`surface_resource_destroy`).
8. `srv_xdg_surface_set_window_geometry` (line 4684): store the geometry on
   the surface and offset composition / use it for placement (larger
   change, lower priority).

## Missing protocol globals to implement, priority

1. `zxdg_decoration_manager_v1` - gives foot SSD and removes the CSD
   subsurface path entirely; also the most visible UX win.
2. `wp_cursor_shape_manager_v1` - proper cursor set without client-side
   cursor surfaces.
3. `xdg_activation_v1` - urgent/attention handling (`bell.urgent`).
4. `wp_fractional_scale_manager_v1` (+ `wp_viewporter`) - HiDPI.
5. `zwp_text_input_manager_v3` - IME for non-Latin input.
6. `xdg_toplevel_icon_v1` - window icons (not used by foot 1.16.2).
7. `wp_presentation` - optional; foot does not warn but frame timing
   improves.

## Caveats

* The pre-existing weston on :88 intermittently renders 1-bit dithered
  content to Xvfb; that is a parent-rig artifact, not instantWM. The GL hook
  log and the :87 screenshots are the reliable evidence.
* Two WMs were running at once for part of the investigation, and both
  bind the same IPC socket path (`/tmp/instantwm-1001.sock`); only queries
  sent to the explicitly bound socket (`INSTANTWM_SOCKET_BIND`) are
  unambiguous. The final runs used a private socket.
* A throwaway probe client (`/tmp/opencode/iwm-inv/probe.c`) confirmed the
  same mechanism in isolation: an offset-0 buffer uploads real pixels, a
  buffer at +80000 uploads the pool's poison bytes at base.
