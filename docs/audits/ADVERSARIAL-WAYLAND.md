# Adversarial Wayland client robustness wave (branch `wt/wladv`)

Base `3389444` (Blood 0.0.22, instantWM Blood port). Worktree
`/home/benjamin/stuff/.worktrees/wladv`; every Blood command used
`--db /home/benjamin/stuff/instantWM-blood/.blood` and
`TMPDIR=/home/benjamin/stuff/.tmp`. Scratch logs/artifacts are under
`/home/benjamin/stuff/.tmp/wladv-*` and `/home/benjamin/stuff/.tmp/wladv-base*`.
The main `/home/benjamin/stuff/instantWM-blood` working tree was not modified.

## 1. Harness and tests

- `instantwm/wayland_adversarial_tests.c` — self-contained in-process
  libwayland client harness (`AdvClient`/`AdvTop`/`AdvPopup`/`AdvLayer`) and
  16 adversarial protocol hooks (`wmwl_test_adv_*`). Each hook opens real
  client sockets against the headless host, drives protocol/error paths, and
  checks host state, event delivery, focus, accounting, fd bounds and
  liveness. Hooks return 1 pass, 0 fail, -1 when no host socket exists.
- `instantwm/backend/wayland/adversarial_wayland_tests.blood` — 17 regression tests
  (1 VM pure test for saturating layer-reserve/logical-size arithmetic, 16
  native headless tests, one per C hook). Each native test installs the Blood
  host hooks (`host_hooks_install`) and opens a fresh 640x480 headless host.
- Existing test harness updates required by stricter protocol validation:
  - `wayland_tests.c` `wmwl_test_popup_placement`: attaches a buffer to the
    parent toplevel and clicks inside it so the client receives a real
    non-zero `wl_pointer.button` serial before `xdg_popup.grab` (previously it
    relied on serial 0 being accepted).
  - `wayland_tests.c` `wmwl_test_input_protocols`: destroys the confined
    pointer object before creating the locked pointer on the same surface
    (`wp_pointer_constraints_v1` allows only one constraint object of any
    kind per surface).
- Temporary base-commit probe harness (for failing-before evidence, not
  committed): `git archive 3389444` under
  `/home/benjamin/stuff/.tmp/wladv-base`, our `wayland_adversarial_tests.c`
  with only the two new-field assertions compiled out, linked directly with
  `clang-19` against the base C host to
  `/home/benjamin/stuff/.tmp/wladv-base-probe`; runner
  `/home/benjamin/stuff/.tmp/adv_runner.c`, log
  `/home/benjamin/stuff/.tmp/wladv-base-probe.log`.

Every native case verifies as applicable: host remains open/responsive, new
clients can still connect/configure/focus, client accounting (`h->surfaces`,
`h->popups`, `h->buffers`, `layer_infos`, selection owner, focus) is
consistent, no protocol error is emitted by the host for valid input, expected
protocol errors are emitted for invalid input, and resource/fd counts stay
bounded.

## 2. Case coverage

Legend: **PASS** (handled correctly, regression test), **FIXED** (was broken,
fixed here with failing-before evidence + regression test), **OPEN**
(documented pending parity/semantic gap), **UX-QUESTION** (not encoded in
tests; needs product decision).

| Adversarial case | Status | Evidence / note |
|---|---|---|
| xdg popup grab with missing/zero/stale serial | **FIXED** | Serial 0 was accepted before any input because `last_pointer_serial`/`last_key_serial` start at 0; stale or zero serials now raise `invalid_grab` (`wayland_xdg.c` `srv_xdg_popup_grab`). Nested child grab whose parent popup is not grabbing also raises `invalid_grab`. Test: `wayland adversarial popup grabs nested dismissal and invalid positioners` (base saw no error). |
| xdg popup nested grab chain and destroy while grabbing | **FIXED/PASS** | Grabbing a child popup of an already-grabbing parent popup is allowed; destroying the child returns the grab to the parent; destroying the parent clears it. Explicit `xdg_popup.destroy` while grabbing releases input redirection. Test: same popup hook; base probe exited at nested dismissal / old code rejected all second grabs. |
| xdg popup nested chain dismissed when parent toplevel dies | **FIXED** | Old `popup_dismiss_tree` cleared the parent popup's link before checking nested children, leaving the child in `h->popups` with a dangling `popup_parent`; recursive subtree dismissal now collects/dismisses children first and sends `popup_done` to both. Base probe: `nested popup subtree not dismissed (1 left)`. |
| xdg popup invalid parent / incomplete positioner / invalid anchor rect / invalid anchor enum | **PASS** | Protocol errors `INVALID_POPUP_PARENT`, `INVALID_POSITIONER`, `INVALID_INPUT` verified; host stays clean after each rejected connection. |
| xdg popup on unmapped/unconfigured parent with extreme positioner values | **PASS** | `INT32_MAX` anchor/size/offset, all valid constraint adjustment bits; no trap, configure size remains positive, host alive. (Positioner solver is still 32-bit arithmetic; see OPEN item 4.) |
| xdg popup `reposition` and reactive popup placement | **FIXED/PASS** | Host now advertises `xdg_wm_base` v5 (`wayland_core.c`); v3 `reposition`/`repositioned`, v4 `configure_bounds` and v5 `wm_capabilities` are reachable and tested. |
| Nested subsurface parent/child/grandchild destroy races | **PASS** | Destroy parent/child in differing orders with nested buffers; render/flush safe; `surface_free` unparents children. Test: subsurface hook. |
| Subsurface parent cycle | **FIXED** | `wl_subcompositor.get_subsurface` only rejected `s == p`; a two-step cycle made `draw_surface_children` recurse forever. Ancestor walk now raises `WL_SUBCOMPOSITOR_ERROR_BAD_PARENT`. Base probe: cycle error not emitted. |
| `wl_subsurface` object outliving its `wl_surface` | **FIXED** | Surface destruction now clears the `wl_subsurface` resource user_data; stale `set_position` is inert instead of writing through freed memory into a reused surface allocation. Regression creates a surface immediately after child destruction, sends stale `set_position(777,888)`, and asserts no host surface got those values. |
| Subsurface sync/desync, `place_above`/`place_below`, below-parent stacking | **FIXED (`wt/proto5`)** | `wayland_surface.c` now caches committed state of effectively synchronized subsurfaces (recursive own/parent sync rule) until parent state applies, releases cached state immediately on `set_desync`/desync commit, double-buffers child addition/position/stacking, and rebuilds committed child order with below-parent, above-parent and sibling `place_above`/`place_below` positions consumed by the renderer; destroy/unmap/parent-destroy clear cached state safely. Native pixel/state tests: `wayland subsurface synchronized commits, desync and nested tree`, `wayland subsurface stacking above and below parent and siblings`. Failing-before log `/home/benjamin/stuff/.tmp/proto5-failing-before.log`. |
| Subsurface input regions and input routing | **FIXED (`wt/proto5`)** | `wayland_core.c` hit testing recursively descends subsurface trees in committed stack order with parent-relative coordinates, per-subsurface committed input regions, root clipping and root window identity (`window_at` climbs to the root while `surface_at` returns the actual hit surface); pointer enter/motion/button and native touch delivery use child-local coordinates. Native test: `wayland subsurface recursive input hit testing and coordinates` (partial/empty input regions, sibling restack, nested grandchild, pointer button/WM window id and touch). Failing-before log `/home/benjamin/stuff/.tmp/proto5-failing-before.log`. |
| Layer-shell all four anchors, margins, negative/huge margins, zero/huge exclusive | **FIXED/PASS** | Placement/size arithmetic uses int64/clamped helpers (`layer_resolved_size`, `layer_clamp_coord`) in `wayland_surface.c`/`wayland_desktop.c`; Blood `layer_reserve`/`layer_work_area` saturate in `i64` and clamps work area >= 1x1. Test: layer hook + VM pure test; base pure arithmetic traps/overflows. |
| Layer-shell validation (invalid layer/anchor/keyboard interactivity, buffer before role) | **FIXED** | `INVALID_LAYER`, `INVALID_ANCHOR`, `INVALID_KEYBOARD_INTERACTIVITY`, `ALREADY_CONSTRUCTED` errors added; base probe failed at missing `invalid_layer`. Zero-dimension without opposite anchors remains leniently accepted (existing clients rely on it; OPEN item 9). |
| Layer-shell exclusive layer grabs/restores keyboard, destroy while exclusive | **PASS** | Auto-exclusive overlay owns `input_keyboard_target`; destroying its surface drops reservation (`layer_infos == 0`) and focus returns to the toplevel; keyboard events resume. |
| Layer order / overlay vs shield hit testing | **PASS (existing)** | Existing `wayland layer menu receives the pointer and a click over its shield` + scene snapshot/hit tests cover stacking order; all pass. |
| fractional-scale duplicate object | **FIXED** | Second `get_fractional_scale` raises `fractional_scale_exists`; base probe saw no error. |
| fractional-scale preferred scale on output changes | **FIXED** | Output configuration scale changes now call `fractional_scale_update_all` (previously only parent-compositor `wl_output.scale` listener did); test sees 120 -> 240. |
| `wl_surface.preferred_buffer_scale` / `preferred_buffer_transform` | **FIXED** | Compositor global bumped to v6; events sent on surface creation and on output scale/transform changes (`surface_preferred_update_all`). Base advertised v4 and sent nothing. |
| Buffer scale 0 / negative / huge and invalid buffer transform | **FIXED/PASS** | Scale clamps to `1..65536`, huge scale keeps logical surface >= 1x1 (`surface_scale`/`wm_logical_size`), invalid transform enum ignored, valid transform stored and exposed via preferred transform. Rendering transform values still unapplied (OPEN item 3). |
| Viewport duplicate/negative source/no_surface after surface destroy | **FIXED** | Viewport request contexts now post `NO_SURFACE` after surface destroy and `BAD_VALUE` for negative source origin; destroying viewport schedules state reset on next commit (state does not stick). Base probe saw no errors for negative source/no_surface. |
| Alpha modifier request after surface destroy | **FIXED** | Context posts `no_surface`; verified. |
| Viewport `out_of_buffer` / fractional-source-without-destination at commit | **OPEN** | Not implemented; see OPEN item 3. |
| Client-destroyed buffer on commit / frame callback | **PASS** | Orphan current buffer stays with `resource == NULL`; frame callback still answered once if buffer is destroyed before present (`AdvFrame` test); replacing buffer frees orphan only when unreferenced. |
| Shared buffer across two surfaces and stale attach | **PASS** | Same buffer attached to two surfaces, destroyed client-side, replaced on each surface in turn: second surface keeps shared orphan until replaced, then freed from `h->buffers`; host alive. |
| shm pool shrink race | **PASS** | `wl_shm_pool.resize(1024)` after 64x64 buffer creation: draw path re-checks current pool size; no read past mapping; host alive. |
| shm `width*4` stride overflow / oversized dimensions | **FIXED** | 64-bit stride comparison plus dimension/pixel caps (`WM_MAX_BUFFER_DIM 8192`, `WM_MAX_BUFFER_PIXELS`); `0x40000001` width previously passed `stride < width*4` via signed overflow. Base probe: no error. |
| fifo duplicate manager / surface_destroyed after surface death | **FIXED** | Duplicate `get_fifo` errors already; `set_barrier`/`wait_barrier` after surface death post `surface_destroyed` via context objects (previously silently ignored). Base probe failed at missing `surface_destroyed`. |
| commit-timing duplicate timer, invalid tv_nsec, duplicate/past/future/huge timestamps, timer destroy | **FIXED** | Added `commit_timer_exists`, `invalid_timestamp`, `timestamp_exists`, `surface_destroyed`; huge `sec*1e9` saturates instead of wrapping into the past; past timestamps are consumed on commit; timer wait clamps to `INT_MAX` ms; destroying timer does not cancel an existing constraint. Base probe failed at `fifo set_barrier after surface` first; huge timestamp assertion is designed to fail on the old overflow. |
| dmabuf zero/huge dimensions, missing plane, duplicate plane index, out-of-range plane, unsupported format, odd strides/offsets, duplicate fds, fd leaks | **FIXED/PASS** | Dimensions capped and validated before plane checks (`INVALID_DIMENSIONS`); missing plane fd raises `INCOMPLETE`; duplicate index/out of range errors verified; unsupported format emits `failed` without killing client; duplicate/overflowed plane fds (same fd twice, `0xffffffff` offset/stride) imported/rendered/destroyed 8x with fd count bounded (< base+2). Base probe failed at huge dims returning `INCOMPLETE` instead of `INVALID_DIMENSIONS`, and missing-plane case would proceed to import. |
| Pointer constraints mixed/duplicate kinds | **FIXED** | Any existing lock/confine on a surface now raises `already_constrained`; base probe saw no error. Existing input-protocol test updated to destroy confine before creating lock. |
| Pointer lock before focus/enter, surface destroy while locked/confined | **FIXED/PASS** | Lock only freezes when its surface is focused; surface destroy makes constraint object inert while keeping the client resource alive so later `destroy` is valid (previously server destroyed the resource and the client's own destroy caused protocol error); confined region clamp and NULL/empty region tested. |
| Pointer constraint region with overflowing rect coords | **FIXED** | `region_clamp`/`point_in_rect`/region subtract use int64; huge `x+w` rect clamps pointer to intended edge `(100,50)` instead of wrapping. |
| Relative pointer before focus / pointer released while relative object alive | **PASS** | No crash; events/teardown safe. |
| keyboard-shortcuts-inhibit duplicate object | **FIXED** | Second inhibitor on same surface raises `already_inhibited`; base probe saw no error. |
| shortcuts inhibit before focus / focus change / destroy race / surface destroy | **PASS/FIXED** | Unfocused inhibitor does not suppress WM keys; focused surface suppresses WM shortcuts and receives keys; destroying inhibitor restores WM keys; surface destruction with live inhibitor object stays safe. Duplicate fix tested. Inhibit while menu/overview remains suppressed by documented host key policy (see UX/parity item 8). |
| xdg-activation token reuse/replay/invalid | **PASS** | First activation emits `NetActiveWindow` client message; replay and unknown token emit nothing; token string remains valid after token object destroy. |
| xdg-activation token overwriting host-minted launch slot (stale startup id/expiry) | **FIXED** | Client token commit now clears ring slot and stamps fresh expiry; previously it inherited old `startup_id`/`expires_ms`. Test fills all 64 ring slots with host-minted launch tokens, commits client token into slot 0, prunes immediately, activates, and checks event + empty launch startup id. Base probe failed at missing event (stale expiry invalidated token). |
| xdg-activation token from dead client / dead requesting surface | **FIXED/PASS** | Token stays transferable after creator disconnect and activates a live explicitly passed surface; activation now resolves the recorded requesting surface only while it is still alive (`surface_by_id`) instead of emitting an event for a dead window id. (Live test covers explicit surface transfer; null-surface fallback fixed in host.) |
| xdg ack without configure / duplicate ack / out-of-order acks / ack storm | **FIXED/PASS** | `ack_configure(0)` and unissued/duplicate serials raise `INVALID_SERIAL`; configure serials are tracked in a 16-entry ring, consumed once; out-of-order acks of two pending configures both accepted. Base probe: ack 0 accepted silently. |
| Commit before first configure / map with pre-configure buffer | **PASS** | Client attaches buffer and commits before configure; MapRequest reports 64x48, map/configure/ack/expose succeed. |
| `set_maximized` + `set_fullscreen` request race | **PASS** | All four requests reach the host event queue in order and client stays alive (no host-side traps/lost events). |
| Touch slots beyond 16, multiple points, cancel, touch on destroyed surface | **PASS** | Active points capped at 16; 24 downs safe; cancel clears all and reaches client; multi-point down/motion/frame; destroying touched surface sends `wl_touch.cancel` and deactivates points; stale motion/up after destroy are no-ops. |
| Transient seat capability misuse (`get_pointer` etc) | **PASS** | Bound transient seat advertises caps 0; `get_pointer` raises `missing_capability`. |
| Transient seat destroy with bound `wl_seat` not released yet | **FIXED** | Destroying transient seat now unlinks/frees server bookkeeping and makes already-bound `wl_seat` resources inert (user_data NULL) instead of destroying them server-side; later client `wl_seat.release` stays valid. Base probe failed: `wl_display error 0: invalid object 11` on release. |
| Transient seat manager destroyed before seats / repeated create / client disconnect | **PASS** | 8 seats created, manager destroyed, alternating seats destroyed, abrupt disconnect; main seat still advertises pointer+keyboard caps. |
| xdg-toplevel-icon invalid non-square/oversized buffer, bad scale, destroyed buffer, immutable mutation | **PASS** | All expected protocol errors delivered; host alive. |
| xdg-toplevel-icon repeated create/destroy, manager/icon destroy ordering, pending icon on destroyed surface | **PASS/FIXED (defensive)** | 12 create/set/destroy cycles + survivor icon survives manager/icon destruction + surface destroy while pending; fd count bounded. Teardown now removes any live surface destroy listeners defensively (base also passes normal client teardown). |
| Disconnect with popup grab / selection / locked pointer / touch / drag target / tablet proximity | **FIXED/PASS** | Popup grab cleared and popups freed; selection owner drops to 0; locked pointer focus cleared; touch points cancelled; drag target disconnect clears `h->drag_focus` (`surface_free` now NULLs it; base probe failed with stale pointer); tablet proximity events after surface/client death are safe. |
| Repeated abrupt disconnect cycles, surface/popup/buffer/fd accounting | **PASS** | 6 cycles with popup+buffer leave `h->surfaces`, `h->popups`, `h->buffers` empty and fd count within +2; fresh client maps/focuses afterwards. |
| Output configuration absurd dimensions/scale | **FIXED** | Host apply rejects >16384 dims / >1024 scale, leaving previous state; base probe `absurd output config accepted`. |
| Output-management custom mode too large | **FIXED** | `set_custom_mode` caps 16384 and raises `invalid_custom_mode`; base probe not reached because first failure was absurd output apply. |
| Output configuration-head lifetime (config destroyed before head object, heap reuse) | **FIXED** | `config_resource_destroy` detaches all heads before freeing config; head destructor only unlinks while attached; base `config_head_resource_destroy` did `wl_list_remove` on a freed config list (UAF). Test destroys cfg, creates cfg2 (same size), sends request on old head, applies cfg2 successfully. |
| Single-pixel buffer arbitrary colour/channel values | **PASS** | Create/attach/commit/render/teardown alive. |
| Bounded memory/fds/resources | **PASS** | dmabuf loop, toplevel-icon loop and disconnect cycle check `/proc/self/fd`; no unbounded host lists remain after disconnects. |

## 3. Bugs found and fixed

### 3.1 Subsurface parent cycle caused infinite render recursion
`wayland_surface.c` `subcompositor_get_subsurface` only checked `s == p`;
`get_subsurface(A, B)` followed by `get_subsurface(B, A)` built a parent cycle
and `draw_surface_children` recursed until stack overflow. Fix: walk the
prospective parent's ancestor chain and post
`WL_SUBCOMPOSITOR_ERROR_BAD_PARENT`. Regression: `adv_subsurface` case (a).

### 3.2 Outliving `wl_subsurface` wrote through freed `WmwlSurface`
There was no back-reference from a surface to its `wl_subsurface` resource;
destroying the child `wl_surface` freed `WmwlSurface` while the client's
`wl_subsurface` proxy stayed usable. A stale `set_position` wrote into reused
heap (verified by reusing the freed surface slot). Fix: store
`subsurface_res` on `WmwlSurface` and clear its user_data in `surface_free`;
the resource becomes inert. Regression: `adv_subsurface` case (b).

### 3.3 Nested popup subtree not dismissed; dangling `popup_parent`
`popup_dismiss_tree` iterated `h->popups` with `popup_root(s)` while
`popup_dismiss` cleared each parent link. The first direct popup cleared its
parent, so nested children no longer matched the root and stayed in
`h->popups` pointing at the dismissed/freed parent surface. Fix: recursive
`popup_dismiss_subtree` (restart scan after each removal since
`popup_remove` self-links nodes) and dismiss descendants on
`xdg_popup.destroy` too. Regression: `adv_popup` case (a); base probe:
`nested popup subtree not dismissed (1 left)`.

### 3.4 Popup grab accepted serial 0 / rejected nested grabs
Before any input event `last_pointer_serial`/`last_key_serial` are 0, so
`grab(seat, 0)` was accepted; a second nested grab was always rejected.
Fix: require a non-zero serial matching a real pointer/key serial; allow a
child popup to grab when its parent popup currently holds the grab, restoring
the parent grab on child destroy; reject grabbing a child of a non-grabbing
popup. Base probe: zero-serial grab no error; regression `adv_popup`
cases (b)/(c)/(c2)/(c3).

### 3.5 `wl_surface.set_input_region` ignored (empty regions stole input)
`surface_set_input_region` was a no-op, so an empty/partial input region
(top-level UI, overlays) still captured pointer/touch hit testing over lower
surfaces. Fix: double-buffered copied rect list on `WmwlSurface`, NULL resets
to infinite, empty region rejects, `surface_accepts_input` applied in
`surface_hit_allowed`; region add/subtract/clamp use int64/bounded math for
overflowing rects. Regression: `adv_input_region`; base probe:
`input region hit testing failed`.

### 3.6 shm `width * 4` signed overflow and unbounded dimensions
`shm_pool_create_buffer` checked `stride < width * 4` in `int32_t`; width
`0x40000001` wrapped `width * 4` to 4 and passed with `stride = 4`, later
feeding huge dimensions into texture upload math. Fix: 64-bit stride check
and `WM_MAX_BUFFER_DIM`/`WM_MAX_BUFFER_PIXELS` caps in `wayland_render.c` and
`wayland_dmabuf.c`; `buffer_texture` re-checks bounds. Regression:
`adv_buffer_lifecycle` case (d); base probe saw no protocol error. Also fixed
`wm_logical_size`/buffer-scale clamp so huge scale never yields a 0x0
surface, and `surface_set_buffer_scale` clamps to `1..65536`.

### 3.7 Viewport/alpha objects became silent after their surface died; viewport state stuck on destroy
Extension handlers stored a raw `WmwlSurface *` and surface teardown set
user_data NULL, silently ignoring later requests; destroying a viewport left
crop/scale state latched forever. Fix: small context objects for viewport,
alpha, fifo and commit-timer resources (`surface_ext_surface_gone` marks
`surface = NULL`), handlers post `NO_SURFACE`/`surface_destroyed` errors,
negative source origin posts `BAD_VALUE`, viewport destroy schedules state
reset on next commit. Regression: `adv_scale` viewport/alpha blocks; base
probe failed at preferred scale events (base advertises v4, no events).

### 3.8 fifo/commit-timing protocol validation and integer overflow
Missing error reporting (`surface_destroyed`, `commit_timer_exists`,
`invalid_timestamp`, `timestamp_exists`) and unchecked `sec * 1e9` (wrapped a
huge timestamp into the past); `set_timestamp` on a past time left
`commit_timed` set forever blocking future timestamps. Fix in
`wayland_desktop_ext.c`: per-object contexts and full validation, saturating
timestamp multiplication, timer wait clamped to `INT_MAX` ms with re-arm,
past timestamps consumed at commit; timer destruction preserves active
constraint. Regression: `adv_fifo_timing`; base probe failed at
`fifo set_barrier after surface: no error`.

### 3.9 dmabuf validation gaps and fd cleanup
Huge dimensions reached plane/format checks (and could import), missing
plane 0 with plane 1 present imported with fd -1, and `wl_drm` prime buffer
dup-failure path double-closed the original fd. Fix: dimension caps and
missing-plane validation before `consumed`; initialize all plane fds to -1;
fix dup-failure close; reject/cap in `dmabuf_texture`. Regression:
`adv_dmabuf`; base probe: huge dims returned `INCOMPLETE` (`3`) instead of
`INVALID_DIMENSIONS` (`5`).

### 3.10 Mixed pointer constraints accepted; constraint objects destroyed on surface teardown
`constraint_common` only rejected same-kind duplicate, so lock+confine on one
surface succeeded against the protocol; surface teardown server-destroyed
constraint resources, so a client's later legal `destroy` hit an invalid
object. Fix: reject any existing lock/confine; `pointer_constraint_surface_gone`
makes resources inert instead of destroying them; region math hardened to
int64. Regression: `adv_pointer_constraints`; base probe: mixed lock+confine
no error. Updated existing input-protocol test to use sequential constraints.

### 3.11 Duplicate keyboard shortcuts inhibitor accepted
`inhibit_shortcuts` incremented the count on a second request instead of
posting `already_inhibited`. Fix in `wayland_input_ext.c`. Regression:
`adv_shortcuts_inhibit`; base probe: no error.

### 3.12 xdg-activation stale ring slot metadata/expiry; dead requesting surface
Client token commit overwrote the ring slot without clearing previous
`startup_id` or `expires_ms`, so an expired host launch slot made the new
client token expire immediately and copied stale launch metadata; activation
also pushed an event for a dead stored surface id. Fix in `wayland_extra.c`:
memset slot and set fresh TTL at commit; resolve stored surface via
`surface_by_id` and emit nothing when dead. Regression: `adv_activation`;
base probe failed at `fresh overwritten activation token: expected host event`.

### 3.13 `ack_configure` accepted serial 0 and arbitrary/duplicate serials
`serial <= configure_serial` accepted 0 before any configure and accepted
duplicate/never-issued values. Fix in `wayland_surface.c`/`wayland_xdg.c`:
16-entry configure serial ring; ack must consume a really sent serial once.
Regression: `adv_configure_acks`; base probe: `ack without configure: expected
protocol error xdg_surface(4), none seen`.

### 3.14 Fractional-scale duplicate and missing preferred events
Second `get_fractional_scale` overwrote the first resource instead of raising
`fractional_scale_exists`; `wl_surface` preferred scale/transform events were
absent because compositor global was v4; output config scale changes did not
call `fractional_scale_update_all`. Fix: duplicate error, compositor global
v6, events on create and output state changes. Regression: `adv_scale`; base
probe: preferred events failed.

### 3.15 Layer-shell extreme arithmetic, validation and missing errors
`layer_surface_place`/`layer_place_update`/commit size resolution used int32
subtraction with attacker-controlled margins (overflow UB); no validation for
invalid layer/anchor/keyboard interactivity or buffer-before-role; Blood
`layer_reserve`/`layer_work_area` added exclusive+margin in i32 and could
trap. Fix: int64/clamped helpers, protocol errors, saturating i64 Blood
policy. Regression: `adv_layer` + VM test; base probe: invalid layer no error.

### 3.16 Transient seat destroyed bound `wl_seat` resources server-side
Destroying `ext_transient_seat_v1` destroyed bound `wl_seat` resources, so a
client calling `wl_seat.release` afterwards got `invalid object`. Fix in
`wayland_transient_seat.c`: destroy global, unlink/free server bookkeeping,
set bound resource user_data NULL and let the client discharge them.
Regression: `adv_seats_touch`; base probe: `invalid object 11`.

### 3.17 Output configuration-head use-after-free and unbounded output sizes
`config_resource_destroy` freed the `WmwlConfig` while enabled head resources
still linked into `cfg->heads`; destroying a head later `wl_list_remove`d
through freed memory. `wmwl_apply_output_config`/`set_custom_mode` accepted
`INT32_MAX` dimensions, which would overflow scene/capture allocations. Fix
in `wayland_output_ext.c`: detach/steal/init head links on config destroy, free
resource-less disabled heads, track `cfg` pointer; cap output dimensions
16384 and scale 1024. Regression: `adv_malformed`; base probe: `absurd output
config accepted`.

### 3.18 Drag focus dangling on target disconnect; session-lock focus pointer
`surface_free` did not clear `h->drag_focus`/`h->drag_origin` (next
`drag_motion` dereferenced freed surface) or `h->lock_focus` (possible UAF
after lock surface destruction). Fix in `wayland_surface.c`. Regression:
`adv_disconnect` case (e); base probe: `disconnect drag target failed`.
Session-lock pointer clearing is defensive (no vendored client helper; see
OPEN item 10).

### 3.19 Toplevel-icon teardown listener defensive fix
`toplevel_icon_teardown` now removes any still-registered surface destroy
listeners before freeing entries. Base probe passes the icon test, so this is
defensive hardening (normal client teardown destroys surfaces first).

### 3.20 Existing tests adjusted for proper protocol validation
- `wmwl_test_popup_placement` now supplies a real serial (parent buffer +
  pointer click).
- `wmwl_test_input_protocols` destroys confine before creating lock.

## 4. OPEN / pending items and residual decisions

These are behaviors not changed in this wave (mostly semantic parity beyond
safety); exact locations and proposed work are recorded so they are not lost.
None leave the host crashed, hung, leaking or unable to serve later clients in
the adversarial suite.

1. **Subsurface synchronized commits and stacking — FIXED (`wt/proto5`)** —
   `wayland_surface.c` implements per-surface pending/committed subsurface
   state: attached buffers, buffer transform/scale, geometry, input region,
   viewport/alpha/content-type/fifo staging and attach offsets are cached for
   effectively synchronized subsurfaces (own sync flag or synchronized parent
   chain, recursive rule) and applied when parent state applies; desynchronized
   commits apply immediately, `set_desync` releases cached state when the
   parent chain is desynchronized, and child addition/position/stacking are
   double-buffered until parent state applies. Committed children are ordered
   bottom-to-top with a below-parent count so `place_above`/`place_below`
   against parent or siblings, including children below the parent, drive draw
   and hit order. Teardown clears cached/staged state and unparents children in
   any order. Tests: `wayland subsurface synchronized commits, desync and
   nested tree`, `wayland subsurface stacking above and below parent and
   siblings`. Residual: viewport/fifo/commit-timing staging is accumulated
   per sync commit rather than fully queued per commit; observed-invalid place
   references are ignored for compatibility with the existing adversarial
   probe instead of posting `BAD_SURFACE`; general non-cursor attach offsets
   are stored but WM-managed surfaces do not relocate on them.
2. **Subsurface input regions and focus routing — FIXED (`wt/proto5`)** —
   `wayland_core.c` `surface_at_filtered`/`surface_tree_hit_at` recursively
   hit-test committed subsurface trees with parent-relative origins, root WM
   clipping and each subsurface's committed input region (empty region falls
   through), preserving layer/popup/lock priority and top-level bar occlusion;
   `surface_at` returns the actual hit surface while `window_at` returns the
   root window id. `wayland_input.c` pointer enter/motion/button delivery uses
   surface origins (child-local coordinates), and `surface_sync_origins`
   mirrors child global origins for unowned coordinate consumers (touch,
   tablet, data-device, constraints). `wayland_surface.c` assigns a unique id
   to newly created subsurfaces so per-contact touch tracking resolves child
   surfaces. Native test: `wayland subsurface recursive input hit testing and
   coordinates`. Residual/UX: in WM touch-capture mode the unowned
   `wayland_touch.c` auto-delivers touches whose hit target is a non-toplevel
   subsurface immediately (still to the actual child/client with local coords)
   instead of offering them to the WM gesture claim path.
3. **Buffer transform logical geometry; viewport advanced validation — FIXED
   (`wt/proto4`)** — `wayland_render.c` already renders all 8 buffer transforms
   (closed on `wt/wlrender`); `wayland_surface.c` `surface_logical_w/h` now
   applies the 90/270/flipped swap (before buffer-scale division) when no xdg
   window geometry is set. `wayland_desktop_ext.c` `viewport_validate_commit`
   posts `out_of_buffer` at commit when the source rect exceeds the non-NULL
   buffer extent (after transform + scale, including a later smaller-buffer
   commit), `bad_size` for fractional source width/height without destination,
   skips NULL buffers and preserves viewport-destroy reset semantics. Tests:
   `wayland buffer transform swaps fallback logical size`,
   `wayland viewport commit validates bounds and fractional sources`.
4. **Positioner solver overflow arithmetic — FIXED (`wt/proto4`)** —
   `wayland_xdg.c` `positioner_geometry`/`positioner_solve` and
   `backend/wayland/wayland.blood` `xdg_positioner_geometry`/`xdg_positioner_solve`
   now use i64 intermediates with int32-clamped outputs; solve keeps
   width/height >= 1 and `popup_place`/`popup_configure_send` clamp
   coordinates/sizes. The native cross-check grid now includes INT32_MIN/MAX
   anchor/offset/size/target cases (1296 grid checks) plus live extreme popup
   configure tests (`wayland positioner solver clamps extreme int32 values in
   both implementations`, `wayland extreme positioner popup keeps positive
   configure`).
5. **xdg-shell v2 + popup `reposition` / `not_the_topmost_popup` — FIXED
   (`wt/proto4`, core bump applied)** — `not_the_topmost_popup` is now posted
   on the client's `xdg_wm_base` resource when `xdg_popup.destroy` targets a
   popup with a child popup (tested natively); `reposition` now validates the
   positioner and mapped state and emits `repositioned` before
   `xdg_popup.configure` and `xdg_surface.configure`; reactive configure
   resend is gated to v3; `configure_bounds` (v4, output logical bounds) and
   `wm_capabilities` (v5, maximize/fullscreen/minimize; window_menu omitted
   while `show_window_menu` is a no-op) are emitted before toplevel configure
   when the resource version permits. **FIXED core bump:** `wayland_core.c` now creates
   `xdg_wm_base` at version `5`, making v3 reposition/repositioned and
   v4/v5 events reachable; existing tests pass on the real opcodes.
6. **Pointer-constraint activation state/details — FIXED except two noted
   residuals (`wt/proto4`)** — `wayland_input_ext.c` now keeps a per-constraint
   linked state machine: `locked`/`confined` are deferred until the surface is
   the focus target with pointer focus and the pointer is inside the region
   (a protocol-permitted warp into a non-empty region keeps the activation
   guarantee), active constraints deactivate on focus/pointer loss or region
   change with `unlocked`/`unconfined`, oneshot constraints become defunct and
   replaceable, persistent ones may reactivate, non-NULL `set_region` is
   double-buffered on `wl_surface.commit` (via `pointer_constraint_commit`
   called from `wayland_surface.c`), and surface destruction emits
   `unlocked`/`unconfined` while keeping the resource inert for later destroy.
   Tests: `wayland pointer constraints defer activation and latch regions on
   commit`. Residuals: `set_region(NULL)` applies immediately to preserve the
   existing adversarial regression that sends `set_region(NULL)` without a
   commit; `set_cursor_position_hint` is stored but not double-buffered or
   applied on unlock.
7. **xdg-activation double `commit` — FIXED (`wt/proto4`)** — matches
   Smithay/Rust: a second `commit` and `set_serial`/`set_app_id`/`set_surface`
   after commit post `xdg_activation_token_v1.already_used`. Test:
   `wayland activation token rejects commit and setters after commit`.
8. **Shortcuts-inhibit events and menu/overview interaction — PARTIAL
   (`wt/proto4`)** — `wayland_input_ext.c` now sends `active` on inhibitor
   creation (matching Rust `WaylandState::new_inhibitor`); `inactive` has no
   trigger because the host has no recovery/user-deactivation path that
   restores shortcuts while the resource lives (focus loss/unmap/surface
   destroy do not send `inactive` per protocol). The `seat` argument remains
   ignored (single logical seat). While an inhibited surface is focused all WM
   key handling including menu/overview navigation keys is still suppressed
   and keys go to the client (existing test and Rust `ShortcutSuppression`
   behavior); keeping a menu/overview escape chord remains a UX question.
   Test: `wayland shortcuts inhibitor emits active and accepts seat`.
9. **Layer-shell `invalid_size` leniency / global v1 — FIXED (`wt/proto4`,
   core bump applied)** — clients requesting `set_size(0, h)` without opposite
   anchors are still accepted and given a compositor-chosen size because
   existing helpers (`tc_layer_map`) and instantmenu-style bootstrap commits
   rely on it; strict `INVALID_SIZE` remains a documented UX/policy choice.
   `set_layer` is now double-buffered (side table applied by
   `layer_surface_commit` on `wl_surface.commit`; mapped surfaces move
   between layer lists and re-place). **FIXED core bump:** `wayland_core.c` now advertises
   `zwlr_layer_shell_v1` at version `4`, so real `set_layer` (since v2) is
   accepted by libwayland-server. The test
   `wayland layer shell set_layer is double-buffered on commit` exercises the
   real opcode once `ls_ver >= 2` and the same handler via
   `wmwl_test_layer_set_layer_request` at v1.
10. **Session lock destruction UAF hardening — regression test added
    (`wt/proto5`)** — `wayland_surface.c` clears `h->lock_focus` when a lock
    surface/dies and the existing lock teardown paths were already hardened;
    the raw-proxy native test `wmwl_test_lock_destroy_uaf` (new
    `wayland_subsurface_tests.c`, `backend/wayland/wayland_tests.blood`) binds
    `ext_session_lock_manager_v1` with raw `wl_proxy_marshal_flags` (no
    vendored client header) and exercises four destruction orders: destroy
    lock-surface role resource then `wl_surface`, destroy `wl_surface` then
    stale role resource, destroy lock object while surface/resources live, and
    abrupt client disconnect while locked. Each asserts `h->lock_focus` and
    `h->session_lock`/`session_locked` are cleared and no stale-pointer crash
    occurs. A temporary probe removing the `lock_focus` clear failed mode 1
    (log `/home/benjamin/stuff/.tmp/proto5-failing-before.log`). No production
    change was required beyond the existing hardening.
11. **`wl_drm` dup-failure double close** — fixed in `wayland_dmabuf.c`
    (`wl_drm_create_prime_buffer` duplicate-plane error path); triggering the
    original path requires fd exhaustion, so the dmabuf regression covers the
    normal duplicate/overflow/cleanup paths rather than forcing dup failure.
12. **Shm dimension cap policy** — `WM_MAX_BUFFER_DIM` (8192) and
    `WM_MAX_BUFFER_PIXELS` (32M) intentionally reject pathological buffers;
    if 8K/higher clients are expected, raise the caps while keeping 64-bit
    overflow checks (a policy choice, not a safety need).
13. **Cursor residuals after `wt/proto5` / `wt/capcursor`** —
    `wl_surface.attach` x/y (and `wl_surface.offset` for v5+) now stores a
    committed buffer delta and decrements the active cursor surface hotspot
    like Smithay/Anvil (negative hotspots clamp at draw/export; v5+ non-zero
    attach raises `invalid_offset`). Cursor surface subsurfaces are composited
    in scene draw order with parent-relative offsets/stacking, and
    `host_cursor_rgba` exports their composited bounding box for shm/solid
    buffers; `wt/capcursor` adds dmabuf cursor buffers and mixed
    shm/solid/dmabuf trees via GL FBO readback through the scene cursor path
    (unsupported dmabuf formats/modifiers fail creation/export without
    crashing; shape cursor fallback remains when the client cursor is
    cleared/destroyed). Remaining residuals/UX: cursor capture
    snapshot/hotspot/position remain logical coordinates while raw-oriented
    captures/scale>1 outputs are not physically scaled; fractional output
    scale remains integer host ABI; same-buffer re-attach before commit hides
    that frame; WM non-default shape does not override a focused client cursor
    (UX decision); focus-gated cursor re-shows the last stored client cursor
    on re-enter without a fresh `set_cursor`.

## 5. Failing-before evidence (base `3389444` C host)

Direct clang probe against the base source tree (same adversarial C harness,
new-field assertions stripped) produced:

```
subsurface      -> expected protocol error wl_subcompositor(1), none seen
popup           -> nested popup subtree not dismissed (1 left)
layer           -> layer invalid_layer: expected protocol error, none seen
scale           -> preferred buffer scale/transform failed
input_region    -> input region hit testing failed
buffer_lifecycle-> shm width overflow: expected protocol error, none seen
fifo_timing     -> fifo set_barrier after surface: expected error, none seen
dmabuf          -> huge dims: expected INVALID_DIMENSIONS(5), got INCOMPLETE(3)
pointer_constraints -> mixed lock+confine: expected error, none seen
shortcuts_inhibit   -> duplicate shortcuts inhibitor: expected error, none seen
activation      -> fresh overwritten activation token: expected host event
configure_acks  -> ack without configure: expected protocol error, none seen
seats_touch     -> transient seat destroy/release: invalid object 11
disconnect      -> disconnect drag target failed (stale drag_focus)
malformed       -> absurd output config accepted
toplevel_icon   -> passed on base (defensive teardown fix only)
```

Log: `/home/benjamin/stuff/.tmp/wladv-base-probe.log`. On the fixed branch
all 16 native hooks and the VM pure test pass (section 6).

## 6. Test and build results (branch `wt/wladv`)

Commands from repo root with
`BLOOD_CC=clang-19 --db /home/benjamin/stuff/instantWM-blood/.blood`
and `TMPDIR=/home/benjamin/stuff/.tmp`:

- `blood check`: **ok**
- Focused adversarial suite (`-k adversarial`, release native under Xvfb):
  28 picked / 28 passed (17 new Wayland tests + 11 X11 adversarial tests),
  0 failed/refused.
- Full VM suite (`blood test --engine vm`): picked=1410, executed=936,
  passed=936, failed=0, skipped=0, refused=474 (exit status 2 expected for
  host-effect/native tests; log
  `/home/benjamin/stuff/.tmp/wladv-vm-full.log`).
- Full native suite (`xvfb-run -a -s "-screen 0 1280x800x24" blood test
  --release --engine native`): picked=1410, executed=1398, passed=1398,
  failed=0, skipped=0, refused=12 (VM-only tape/search tests; exit status 2
  expected; log `/home/benjamin/stuff/.tmp/wladv-native-full.log`).
- Release build (`cd instantwm && blood build --release`):
  `ok: built instantwm.main -> instantwm`.

## Client cursor hardening addendum (branch `wt/cursor`, base `4eb4e1c`)

`wl_pointer.set_cursor` now hardens the adversarial edges that were previously
ignored entirely (`pointer_set_cursor` no-op):

- **Serial/focus gate:** requests with a serial other than the latest
  `wl_pointer.enter` serial, or from a client without current pointer focus
  (unless updating the current cursor surface), are ignored without state
  change; `set_cursor(NULL)` only hides when the client is focused/current.
- **Role conflicts:** passing a surface that already has another role
  (xdg toplevel/popup, layer, lock, subsurface, input popup or xdg-surface
  object) posts `wl_pointer.error.role` and leaves the cursor state untouched;
  a surface that acquired `WM_ROLE_CURSOR` is rejected by
  `xdg_wm_base.get_xdg_surface`/topmost role, layer-shell, session-lock,
  subsurface and input-method popup role checks (`...error.role`). Native
  `wmwl_test_client_cursor_roles` verifies both directions via live protocol
  errors and checks the host cursor state stays clean.
- **Bad hotspots/buffers/sizes:** negative and huge (`1000`, `INT32` scale)
  hotspots clamp to the logical cursor bounds; bufferless/NULL-buffer cursor
  surfaces hide the cursor and export nothing; buffer_scale 0/huge goes through
  `surface_scale` clamp; buffer_transform is bounds-checked to 0..7; shm
  buffers are re-validated per export (`shm_buffer_fits`, stride, format
  ARGB/XRGB) before pixel reads; single-pixel/solid and dmabuf cursor buffers
  are bounded to one surface buffer and never dereference missing pool data.
- **Lifetime races:** surface destroy listener clears the active cursor and
  texture invalidation path; replacing the cursor removes the old listener;
  wl_pointer destroy clears state when the client's last pointer disappears;
  abrupt client disconnect during an active cursor (and on an inactive
  cursor-role surface) restores the WM/compositor shape cursor; `wmwl_close`
  destroys clients while cursor updates are guarded (`h->open`) and all cursor
  listeners are detached. Native tests cover active-surface destroy, bufferless
  surface, abrupt disconnect and role-error disconnect; failing-before probe
  (pointer_set_cursor disabled) fails all 5 cursor tests (log
  `/home/benjamin/stuff/.tmp/cursor_failing_before.log`).
- **Residual not covered by adversarial inputs (historical `wt/cursor`
  snapshot):** attach x/y hotspot decrement and cursor subsurface traversal
  landed on `wt/proto5`; dmabuf client cursor capture export landed on
  `wt/capcursor` (unsupported dmabuf formats/modifiers fail creation/export
  without crashing and dead-buffer attach is inert); cursor-session snapshot
  scaling on output scale>1/transform still follows the wlrender raw-capture
  residual. See `docs/architecture/PARITY.md` wave notes for UX questions (WM shape vs client
  cursor precedence, focus-enter cursor reuse).

## 7. Protocol semantic residuals wave (branch `wt/proto4`, base `4eb4e1c`)

Owned-file follow-up to §4 items 3-9. Fixed: buffer-transform fallback logical
size; commit-time viewport `out_of_buffer`/fractional-source `bad_size` with
reset semantics; i64/clamped positioner solver (C + Blood, 1296-case extreme
cross-check); `xdg_popup.destroy` `not_the_topmost_popup`; corrected
`repositioned`-before-`configure` ordering/validation and version-gated
v4/v5 toplevel events; double-buffered layer-shell `set_layer`;
pointer-constraint focus/pointer-enter/region activation, commit-latched
non-NULL `set_region`, oneshot defunct and `unlocked`/`unconfined` on
deactivation/surface destroy; xdg-activation `already_used`; shortcuts
inhibitor `active` event.

Core bumps applied in `wayland_core.c`: `xdg_wm_base` is created at v5 and
`zwlr_layer_shell_v1` at v4, so v3 reposition/repositioned, v4/v5 events and
real `set_layer` (since v2) are reachable and covered by the native tests.

Residuals/UX: `set_region(NULL)` immediate clear compatibility; pointer
`set_cursor_position_hint` not double-buffered/warped; shortcuts `inactive`
has no trigger and `seat` ignored (single seat); layer `set_size(0,h)` leniency
kept; menu/overview inhibited-key suppression unchanged (UX question).
Validation: `blood check` ok; full VM 1498 picked / 975 executed / 975 passed
/ 523 refused; full native release under Xvfb 1498 picked / 1486 executed /
1486 passed / 12 refused; release build ok. Failing-before log
`/home/benjamin/stuff/.tmp/proto4-failing-before.log` (7 new tests fail with
temporary behavior-disable); detailed matrix in `docs/audits/QA-FINDINGS-WL2.md`.


## 8. Subsurface, cursor and session-lock residual wave (branch `wt/proto5`, base `3453c51`)

Worktree `/home/benjamin/stuff/.worktrees/proto5`; all Blood commands used
`--db /home/benjamin/stuff/instantWM-blood/.blood` and
`TMPDIR=/home/benjamin/stuff/.tmp`. Owned files only: `wayland_surface.c`,
`wayland_core.c`, `wayland_host.h`, `wayland_render.c`, `wayland_input.c`,
`wayland_hostwin.c`, `wayland_image_capture.c` (no code change needed), new
`wayland_subsurface_tests.c` + `package.blood`, `wayland_cursor_tests.c`,
`wayland_tests.c`/`wayland_adversarial_tests.c` (unchanged beyond earlier
additions), `backend/wayland/wayland_tests.blood`, `backend/wayland/wayland_cursor_tests.blood`,
`backend/wayland/adversarial_wayland_tests.blood`, docs. Unowned files
(`wayland_touch.c`, `wayland_tablet.c`, `wayland_input_ext.c`,
`wayland_desktop.c`, etc.) were not modified.

- **Subsurface semantics (items 1 + 2):** per-surface synchronized commit
  cache with recursive sync rule, parent-gated application, immediate
  desync/`set_desync` application, double-buffered child add/position/stacking,
  below-parent and sibling ordering consumed in draw/hit order, safe
  unmap/parent-destroy/destroy teardown; recursive hit testing with input
  region intersection, root clipping, actual-surface pointer/touch delivery and
  child-local coordinates; unique subsurface ids for touch/resource tracking.
  Native tests: `wayland subsurface synchronized commits, desync and nested
  tree`, `wayland subsurface stacking above and below parent and siblings`,
  `wayland subsurface recursive input hit testing and coordinates`.
- **Cursor residuals:** `wl_surface.attach` x/y (`wl_surface.offset` v5+)
  hotspot decrement on the active client cursor; cursor subsurface trees
  composited in scene draw order at cursor position with offsets/stacking, and
  exported as composited shm/solid cursor-tree snapshots; existing cursor tests
  stay green. Native tests: `wayland client cursor applies attach x/y hotspot
  decrement`, `wayland client cursor composites and exports subsurface tree`.
  Remaining residuals listed in §4 item 13 (dmabuf cursor capture export was
  closed on `wt/capcursor`; logical capture snapshot scaling, same-buffer
  re-attach timing, WM shape precedence, focus re-enter reuse remain).
- **Session lock destruction regression (item 10):** raw-proxy
  `wmwl_test_lock_destroy_uaf` covers four destruction/disconnect orders and
  verifies `lock_focus`/lock state cleared with no UAF; no production change
  needed beyond existing `surface_free` hardening.
- **Failing-before evidence:** temporary behavior disables (source restored;
  log `/home/benjamin/stuff/.tmp/proto5-failing-before.log`): forcing
  `surface_effectively_sync=0` failed sync test stage 2; disabling place
  reorder failed stack test stage 2; disabling tree descent failed hit test
  stage 1; disabling cursor offset decrement failed attach-offset test;
  disabling cursor tree draw failed cursor-subsurface test stage 3; removing
  `lock_focus` clear failed lock mode 1.
- **Validation:** `blood check` ok; release build ok; full VM picked=1518
  executed=979 passed=979 refused=539 0 failures; full native release under
  Xvfb picked=1518 executed=1506 passed=1506 refused=12 0 failures (logs
  `/home/benjamin/stuff/.tmp/proto5-{vm,native}-full.log`).

## 9. dmabuf client-cursor capture/export wave (branch `wt/capcursor`, base `b2b003f`)

Worktree `/home/benjamin/stuff/.worktrees/capcursor`; all Blood commands used
`--db /home/benjamin/stuff/instantWM-blood/.blood` and
`TMPDIR=/home/benjamin/stuff/.tmp`. Owned files only: `wayland_render.c`,
`wayland_hostwin.c`, `wayland_host.h`, `wayland_cursor_tests.c`,
`backend/wayland/wayland_cursor_tests.blood`, docs. `wayland_image_capture.c` needed no
production change (cursor-session frames already call `host_cursor_rgba`;
dmabuf frame targets already write through EGLImage/FBO).

- **dmabuf export/readback:** `host_cursor_rgba` accepts importable dmabuf
  cursor buffers and trees containing dmabuf nodes. Query calls return logical
  tree bounds/hotspot without rendering; data export renders the whole tree
  through `capture_cursor_tree_rgba` (`wayland_render.c`) into an offscreen
  RGBA FBO using the same `draw_cursor_surface_tree` path as the scene
  (premultiplied `GL_ONE/GL_ONE_MINUS_SRC_ALPHA`, buffer_scale/
  buffer_transform/viewporter source+destination, alpha modifier, child
  offsets/stacking, opaque XRGB draw modes), reads back with `glReadPixels`
  and flips to top-down RGBA. Preflight rejects unusable textures/EGLImages;
  GL state is saved/restored. Shm/solid-only trees keep the direct software
  export; mixed trees composite identically to the scene.
- **Capture sessions/live updates:** pointer-cursor sessions inherit dmabuf
  export through `host_cursor_rgba`; live enter/leave/position/hotspot,
  constraint size updates, shm frames and dmabuf frames are covered.
  `buffer_draw_mode` fallback mirrors the Blood dmabuf XRGB opaque table.
- **Unsupported formats/modifiers/cleanup:** unsupported dmabuf
  modifier/format creation fails with `failed`; attaching the dead buffer is
  inert (no crash/pixels/export), and destroying the cursor surface restores
  the shape cursor fallback. Surface/buffer destroy in both orders frees
  dmabuf `WmwlBuffer`s/EGLImages/textures with no leak.
- **Tests:** new native headless tests `wayland dmabuf client cursor exports
  pixels and capture frames` and `wayland dmabuf client cursor composites
  mixed subsurface tree` (existing 7 cursor tests still pass; targeted cursor
  suite 39/39). Failing-before: disabling `capture_cursor_tree_rgba` failed
  both new tests (`dmabuf export failed`, `dmabuf tree export pixels wrong`;
  log `/home/benjamin/stuff/.tmp/capcursor-failing-before.log`).
- **Validation:** `blood check` ok; release build ok; full VM picked=1533
  executed=989 passed=989 refused=544 0 failures; full native release under
  Xvfb picked=1533 executed=1519 passed=1519 refused=15 0 failures (3
  concurrent shared-store superseded refusals; logs
  `/home/benjamin/stuff/.tmp/capcursor-{vm,native}-full.log`).
- **Residual/UX:** cursor capture snapshots/hotspots/positions remain logical
  and raw-oriented on scale>1/rotated outputs (unchanged wlrender policy);
  fractional output scale integer host ABI; same-buffer cursor re-attach frame
  timing; WM non-default shape vs client cursor precedence; focus re-enter
  reuses last client cursor; non-opaque solid cursor software export retains
  its existing premultiply behavior while mixed dmabuf trees use the scene GL
  path; unsupported dmabuf cursor buffers draw/export nothing rather than
  substituting a shape cursor while the client cursor is active.
