# Backend service conformance matrix

`pub service Backend` in `instantwm/runtime/backend.blood` uses default bodies
where test doubles and single-backend providers do not need an effect. That makes
a missing production override invisible to `blood check`. This matrix is checked
by `scripts/check_backend_conformance.py`, which parses the service, the
production `Backend` layers, and the table below. `impl` means at least one layer
in the production stack overrides the method; `noop` means inheriting the
default body is deliberate and requires a reason.

An `inert` method satisfies a required signature with an empty body or
discarded arguments. This status requires a reason. The checker reads the
actual layers around each `run_session` call in `session.blood`.

| Method | X11 | Nested | DRM |
| --- | --- | --- | --- |
| animate_surface | noop: X11 uses per-frame Configure | impl | impl |
| apply | impl | impl | impl |
| apply_cursor_config | noop: X11 cursor configuration uses the bar/cursor host path | impl | impl |
| apply_fonts_config | impl | impl | impl |
| apply_input_config | noop: X11 input config is config-only like Rust | impl | impl |
| apply_monitor_config | impl | impl | impl |
| apply_visibility | impl | impl | impl |
| begin_interactive | impl | noop: WM drives interactive geometry via Configure | noop: WM drives interactive geometry via Configure |
| create_bar | impl | impl | impl |
| create_overlay | impl | impl | impl |
| fd | impl | impl | impl |
| flush | impl | impl | impl |
| grab_bindings | impl | noop: compositor matches incoming keys directly | noop: compositor matches incoming keys directly |
| grab_drag_pointer | impl | noop: compositor owns all pointer events and set_cursor applies the drag shape | noop: compositor owns all pointer events and set_cursor applies the drag shape |
| grab_server | impl | noop: no X11 server freeze | noop: no X11 server freeze |
| key_policy | noop: X server delivers keys directly and the runtime consumes bindings | impl | impl |
| next_event | impl | impl | impl |
| pointer_button_policy | noop: X server delivers pointer buttons directly and the runtime consumes bindings | impl | impl |
| pointer_button_mask | impl | impl | impl |
| pointer_drag_grab_held | impl | noop: compositor delivers pointer events without a WM drag grab | noop: compositor delivers pointer events without a WM drag grab |
| numlock_mask | impl | noop: Wayland/DRM hosts have no X11 modifier mask | noop: Wayland/DRM hosts have no X11 modifier mask |
| outputs | impl | impl | impl |
| paint_bar | impl | impl | impl |
| pointer_location | impl | impl | impl |
| read_props | impl | impl | impl |
| region_selection_program | noop: default is X11 instantslop | impl | impl |
| screen_rect | impl | impl | impl |
| set_colors | impl | impl | impl |
| set_cursor | impl | impl | impl |
| set_keyboard_layout | impl | impl | impl |
| spawn_env | noop: X11 inherits DISPLAY and launch metadata without activation tokens | impl | impl |
| sync_ewmh | impl | impl | impl |
| sync_modal_atom | impl | impl | impl |
| sync_portal_triggers | impl | noop: host key policy defers every key and the runtime consumes portal triggers | noop: host key policy defers every key and the runtime consumes portal triggers |
| sync_workspaces | noop: standalone X11 uses EWMH desktops instead of ext-workspace | impl | impl |
| toplevel_drag_ack | noop: no xdg-toplevel-drag host on standalone X11 | impl | impl |
| touch_pending | noop: no deferred touch host on standalone X11 | impl | impl |
| touch_verdict | noop: no deferred touch host on standalone X11 | impl | impl |
| ungrab_drag_pointer | impl | noop: compositor owns all pointer events; set_cursor restores the shape | noop: compositor owns all pointer events; set_cursor restores the shape |
| ungrab_server | impl | noop: no X11 server freeze to release | noop: no X11 server freeze to release |
| window_protocol | noop: default X11 protocol is correct for pure X11 windows | impl | impl |

Run `scripts/check_backend_conformance.py` whenever the `Backend` service or a
production layer changes.

## Behavioral coverage

Both Wayland stacks provide the same parameterized `WaylandBackend` layer;
the checker verifies the production provider tables and method-body
consistency for shared layers. Only event polling, file descriptors,
flushing, screen and output queries, monitor configuration and input
configuration may differ between transport paths.
It also checks direct calls for focus reconciliation, frame completion,
VT switching, seat cleanup, pad dispatch, tap dragging, scanout reuse and
X11 RandR subscription. These are structural
checks. A call in a dead branch can still satisfy them.

- [Shared events](../instantwm/backend/common/event_parity_tests.blood) explores
  the shared wire kinds, three target classes and two input variants. Both
  production translators must return the same nonempty event, including its
  payload. The model uses representative values and one activation message.
- [Renderer publication](../instantwm/backend/wayland/core/wayland_tests.blood) checks
  importable-format, render-node and timeline-support combinations. The C startup check requires renderer selection
  before publishing GPU globals on both desktop backends. The native
  `wl_drm` test pins Mesa's PRIME signature independently of the paired
  headers. [Nested session testing](../scripts/check_nested_session.sh)
  also maps a real Kitty window when installed.
- [Commit lifecycle](../instantwm/backend/wayland/core/wayland_lifecycle_tests.blood)
  explores replacement, state-only commits, deadlines and flush conditions. The native DRM test compares attempted submissions,
  presentations and remaining damage for every combination of seat, damage, submission result and blocked work.
- [DRM session tests](../instantwm/backend/drm/wayland_drm_tests.blood) check every
  combination of active and pending state against pause, resume, hotplug,
  an ignored event and dispatch. A native fixture varies connector, CRTC,
  plane, mode, lease and desktop status over the connector/CRTC/plane/mode/lease/desktop-status combinations. It checks
  flip lookup after slot movement and retirement. It uses synthetic object
  IDs and exercises no kernel modeset.
- The same fixture suite runs Ctrl+Alt+F3 through XKB without switching
  the test machine's VT, checks stale pad events and drives the runtime
  input tick with a touch slot already down. The real Wayland repeat timer
  test releases Super first and checks subsequent typing reaches the client.
- Native clients exercise presentation feedback, FIFO, timed commits and
  releases through both flush paths. The synthetic DRM host replaces KMS
  submission. Its layer-shell test also checks keyboard ownership and
  Super+Enter after disconnect. Physical device checks live in the
  [backlog](BACKLOG.md#physical-seat-acceptance).

When adding a capability, specify its observable effect, the backends that
own it, and one failure case. Use a shared implementation where possible.
Exercise the production entry points from a native test whenever a model
depends on C dispatch. New hardware or protocol features outside this
contract require their own checks.
