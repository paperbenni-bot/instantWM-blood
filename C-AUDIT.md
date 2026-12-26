# Where Blood and C meet

The [December 23 audit](docs/C-AUDIT-HISTORY.md) describes an older checkout.
Several of its proposed extractions have landed. The [code map](docs/CODEMAP.md)
lists the current modules.

## What belongs where

| Responsibility | Owner | Example |
| --- | --- | --- |
| Choosing what the WM should do | Blood | Tag visibility, focus, layout, animation and output selection |
| Deciding a protocol transition from values | Blood, with a small C-callable entry point when needed | Toplevel map, expose and withdrawal decisions in `backend/wayland_commit.blood` |
| Observing and executing protocol operations | C | Dispatching Wayland callbacks, posting events and releasing buffers in `wayland_surface.c` |
| Native resources and generated bindings | C | XCB connections, Wayland listeners, GBM buffers, EGL contexts, kernel descriptors |

There are about 34,000 lines in the 37 host implementation files under
`instantwm/` after excluding protocol bindings and dedicated tests. This
includes comments and some embedded test helpers. A line count cannot tell
how much policy is still in a host.

## Worked example

A toplevel can lose its drawable flag during attach, before the next commit.
The host records whether content was previously committed and holds a pending
null attachment across FIFO or timer delays. Blood's `toplevel_commit_plan`
decides whether to request mapping, expose content or withdraw the window.
The C side executes those actions against live resources.

The [lifecycle model](instantwm/backend/wayland_lifecycle_tests.blood)
explores five phases under commit, attach, detach, show and hide operations.
It checks the resulting phase against independent expectations. The native
trace in `wayland_tests.c` also exercises buffer identity, delayed commits and
the stacking list. Comparing two paths that share the same planner can catch
wiring errors, but only the independent expectations check the rule itself.

## Scene targeting

The native pointer, drag and border queries share a reverse walk of live
Wayland lists. The [Blood reference](instantwm/backend/wayland_scene.blood)
assigns each root a paint pass and an order within it. Native tests compare
the two on a grid, including overlapping bars and a popup over a window.
A separate client test in `wayland_subsurface_tests.c` checks child-local
events. The flat snapshot cannot represent child trees or input regions.
Keeping list traversal in the host avoids copying a scene on every motion.

## Delayed commits

Blood's `commit_wait_plan` tracks the FIFO and timer obligations separately.
The host supplies the requested barrier, clock comparison and completion
events. A presentation clears a FIFO wait. A timer callback clears a time
wait. Only the last outstanding condition releases the held attachment.
The native code owns timer handles, synchronized child caches and buffer
references. It keeps a timestamp for the next commit separate from the
active deadline.

The [schedule model](instantwm/backend/wayland_lifecycle_tests.blood)
explores 30 states with two buffer identities, null attachments and both
completion orders. It checks which buffer remains visible during a hold.
Native tests cover first content, superseded attachments, uncommitted
timestamps, synchronized children, popups and teardown. The model does
not simulate kernel fence readiness, reference counts or wall-clock time.

## XWayland policy

The XWM uses Blood defaults for launcher focus, EWMH state decoding,
WM_STATE transitions, property flags and clipboard ownership. Null hook
overrides restore those defaults. The old C rules live in `wayland_tests.c`
as independent references behind the existing `*_fallback` test functions.
The [differential tests](instantwm/backend/xwayland_tests.blood) exercise
both implementations. The host still owns XCB connections, atoms, resource
lifetimes and event delivery.
