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

## Remaining candidates

- XWayland. Several host policies already call `backend/xwayland.blood`.
  Separate fallback implementations used as test oracles from production
  code when all initialization paths install the Blood callbacks.
- Timed and synchronized surface commits. Model pending, held and superseded
  attachments before moving further scheduling decisions. Keep actual
  reference ownership, listener teardown and fence readiness in the host.

For each extraction, drive the production function with a finite state model
or an independent reference. Include malformed inputs, cancellation and
resource reuse. Keep native integration tests for effects and object lifetime.
