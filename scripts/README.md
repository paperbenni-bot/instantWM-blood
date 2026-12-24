# Screenshot harness

Scripted capture and analysis of the X11 backend under Xvfb. The harness is
how the screenshots in the README are produced and how border/layout
regressions are caught with numbers instead of eyeballing PNGs.

```
scripts/capture_scenarios.sh [OUTDIR]      # run the WM, capture scenarios
scripts/analyze_screenshots.py OUTDIR       # check the captures, non-zero on FAIL
scripts/capture_cursor_shapes.sh            # nested-session nine-cursor check
```

`capture_cursor_shapes.sh` runs the nested Wayland backend under
Xvfb + weston with one floating window, moves the pointer over the interior
and the eight resize-band directions, and checks that nine distinct cursor
bitmaps appear (crops + metrics land in `scripts/cursor-out/`).

## Parallel agent worktrees

```
scripts/agent_worktree.sh new NAME [BASE]   # worktree + branch wt/NAME
scripts/agent_worktree.sh rm NAME --force   # remove; then prune/branch -D
scripts/agent_worktree.sh list
```

Worktrees live in `../.worktrees/NAME` and stay ~11 MB because Blood's build
store is shared explicitly with `--db ../instantWM-blood/.blood` (Blood
refuses a symlinked `.blood`). Inside a worktree run
`BLOOD_CC=clang-19 blood <verb> --db /home/benjamin/stuff/instantWM-blood/.blood`.
Remove every worktree right after merging its branch; the `rm` subcommand
prunes and deletes the merged branch too.

The shared store records which checkout it last synced in
`.blood/k2-cache/checkout-root.main`. When several worktrees use the same
`--db`, point that marker at your worktree before running Blood:
`printf '%s' "$PWD" > <main-repo>/.blood/k2-cache/checkout-root.main`.
Concurrent runs race on this marker (a test/build can transiently pick up the
other checkout or be superseded); rerun when the store is quiet if you see a
workspace warning naming another worktree.

`OUTDIR` defaults to `/tmp/instantwm-scenarios`.

## Requirements

- `Xvfb`, `xdotool`, `xwininfo`, `xprop`, ImageMagick `import`
- `python3` with PIL (`apt install python3-pil`)
- the X clients the scenarios launch: `xclock`, `xterm`, `gtk3-demo`,
  `kitty` (optional: skipped when it does not map), `xmessage`

## Capturing

Build the WM first (from a clean snapshot of the commit you want to test):

```sh
cd instantwm && blood build instantwm.main --release
cd .. && scripts/capture_scenarios.sh
```

Each scenario runs in a fresh WM session on one shared `Xvfb`
(1600x900x24) and writes its own directory:

```
OUTDIR/<scenario>/
  screen.png            import -window root
  root-children.txt     xwininfo -root -children (stacking order)
  windows/<id>.xwininfo geometry, border width, map state per top level
  windows/<id>.props    WM_CLASS / WM_NAME
  meta.txt              expectations read by the analyzer
  wm.log, clients.log   process output
```

Scenarios:

| name | what it exercises | expected visible | expected border |
|---|---|---:|---:|
| `tiling_1` | one tiled client | 1 | 0 (single tile strips the border) |
| `tiling_2` | xclock + xterm | 2 | 3 |
| `tiling_3` | + gtk3-demo | 3 | 3 |
| `tiling_4` | + kitty (or xeyes when kitty does not map) | 4 | 3 |
| `floating` | toggle one window floating (`Super+Shift+Space`), center it, xmessage dialog | 4 | 3 |
| `tags` | `Super+2`, then two clients on the second tag | 2 | 3 |
| `overview` | `Super+E` | 2 | 3 |

Everything is torn down by PID / process group; the script never kills
processes by name. Environment knobs: `INSTANTWM_BIN`, `SCENARIOS`,
`SCREEN_W`, `SCREEN_H`, `WAIT_TIMEOUT`, `SETTLE`.

Key chords are sent with the modifier press spaced out from the key press and
retried until the visible layout changes: xdotool's default zero-delay chord
is racy under XTEST and a key grab can silently miss it.

## Analysis

`analyze_screenshots.py` reads a scenario directory (or a parent of several)
and checks:

- `bar_presence` - exactly one override-redirect bar window,
  `1600x33` at `y=0`
- `bar_text` - the bar crop has > 100 unique colours and an antialiased
  light-on-dark cluster (catches an empty/undrawn bar)
- `window_count` - mapped managed clients == `meta.txt` expectation
- `border_width` - every mapped client's border equals the expected width
- `border_color` - for borders >= 2, at least 50 % of the visible ring
  pixels are the theme colour `0x89B4FA`, on all four sides. Ring pixels
  covered by a window stacked above (or off-screen) are not judged
- `tiling_overlap` - tiling scenarios only: outer rects do not overlap
- `work_area` - tiling scenarios only: outer rects stay inside the
  screen minus the bar

Geometry follows the X convention that `xwininfo` reports: `x, y` is the
outer upper-left corner (the border is drawn inside it) and `Width/Height`
is the content size, so `outer = (x, y, w + 2b, h + 2b)`.

```
$ scripts/analyze_screenshots.py /tmp/instantwm-scenarios
...
TOTAL: 66 checks, 66 PASS, 0 FAIL
```

Exit status is 1 when any check fails, so it plugs into CI directly.

## Notes

- A client can change its own border pixel at any time (`ChangeWindowAttributes`
  is not redirectable). `xeyes`, for example, resets its border to black after
  the WM sets it; that is client behaviour, not a WM bug, so the scenarios use
  other clients.
- The overview cards are only as good as the current overview layout; the
  harness reports what is actually on screen, ugly or not.
