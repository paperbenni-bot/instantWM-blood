#!/usr/bin/env python3
"""Analyze screenshot scenario directories produced by capture_scenarios.sh.

Every scenario directory contains:
  screen.png          full-screen capture (import -window root)
  root-children.txt   xwininfo -root -children (stacking order)
  windows/*.xwininfo  one xwininfo dump per top-level window
  windows/*.props     WM_CLASS / WM_NAME / _MOTIF_WM_HINTS for identification
  windows/*.state     placement/focus recorded from the WM's IPC WindowList
  meta.txt            scenario expectations written by the capture script

Geometry convention: xwininfo reports the *outer* upper-left corner (the X
border is drawn inside it) and the content size. So for a window at (x, y)
with size (w, h) and border b:
  content rect = (x + b, y + b, w, h)
  outer rect   = (x, y, w + 2b, h + 2b)

The analyzer checks the capture against the WM's contracts:

  bar_presence   exactly one 1600x33 override-redirect window at y=0
  bar_text       the bar contains real antialiased text (>100 unique colours
                 plus a light-on-dark / dark-on-light pixel cluster)
  window_count   number of mapped on-screen managed clients == expected_visible
                 (tag-hidden windows parked off-screen are reported separately)
  border_width   every on-screen managed client's border matches the contract:
                 meta expected_border, or 0 when the client asks for no
                 decorations via _MOTIF_WM_HINTS (e.g. gtk3-demo CSD)
  border_color   for windows with a border >= 2: >=50% of the visible ring
                 pixels (the band between content and outer rect) are the
                 focus-aware border colour for the captured state:
                   normal      0x313244 unfocused (tiled or floating)
                   tile_focus  0x89B4FA focused tiled
                   float_focus 0xA6E3A1 focused floating
                 checked on all four sides. Pixels covered by a window stacked
                 above are not judged.
  tiling_overlap tiling scenarios only: outer rects of on-screen managed
                 clients do not overlap pairwise
  work_area      tiling scenarios only: every outer rect lies inside the
                 screen minus the bar
  tiling_fill    tiling scenarios only: the union of outer rects covers the
                 whole work area with no gaps
  menu_present   menu scenarios (expected_menu=1): instantmenu's override-
                 redirect dmenu-style chooser is mapped inside the screen
                 below the bar
  menu_text      the chooser crop has >100 unique colours and a light-on-dark
                 antialiased text cluster (catches an empty instantmenu)

Overview cards keep their unscaled sizes and may intentionally overlap or
extend off-screen, so overview scenarios set tiling=0 and only the bar,
window-count and focus-aware border checks apply.

Usage:
  scripts/analyze_screenshots.py OUTDIR [--only NAME ...] [--verbose]

OUTDIR may be a single scenario directory or a parent containing several.
Exit status is 1 when any check FAILs, 0 otherwise.
"""

import argparse
import os
import re
import sys
from dataclasses import dataclass

try:
    from PIL import Image
except ImportError:  # pragma: no cover - environment guard
    sys.stderr.write(
        "analyze_screenshots: Python PIL is required (apt install python3-pil)\n"
    )
    sys.exit(2)

NORMAL_RGB = (0x31, 0x32, 0x44)
NORMAL_HEX = "0x313244"
TILE_FOCUS_RGB = (0x89, 0xB4, 0xFA)
TILE_FOCUS_HEX = "0x89B4FA"
FLOAT_FOCUS_RGB = (0xA6, 0xE3, 0xA1)
FLOAT_FOCUS_HEX = "0xA6E3A1"


@dataclass
class Window:
    wid: str
    x: int
    y: int
    w: int
    h: int
    border: int
    viewable: bool
    override: bool
    name: str = ""
    placement: str = "tiling"
    focused: bool = False
    motif_borderless: bool = False

    @property
    def outer(self):
        return (self.x, self.y, self.w + 2 * self.border, self.h + 2 * self.border)

    @property
    def content(self):
        return (self.x + self.border, self.y + self.border, self.w, self.h)

    def label(self):
        return f"{self.wid} {self.name}".strip()


def parse_xwininfo(path):
    with open(path, encoding="utf-8", errors="replace") as fh:
        text = fh.read()

    def num(pattern):
        m = re.search(pattern, text, re.MULTILINE)
        return int(m.group(1)) if m else None

    wid = re.search(r"Window id: (0x[0-9a-fA-F]+)", text)
    x = num(r"^  Absolute upper-left X:\s+(-?\d+)")
    y = num(r"^  Absolute upper-left Y:\s+(-?\d+)")
    w = num(r"^  Width:\s+(\d+)")
    h = num(r"^  Height:\s+(\d+)")
    border = num(r"^  Border width:\s+(\d+)")
    if wid is None or None in (x, y, w, h, border):
        return None
    return Window(
        wid=wid.group(1),
        x=x, y=y, w=w, h=h, border=border,
        viewable="Map State: IsViewable" in text,
        override="Override Redirect State: yes" in text,
    )


def read_text(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            return fh.read()
    except OSError:
        return ""


def read_props_name(text):
    # WM_CLASS(STRING) = "instance", "Class"
    m = re.search(r'WM_CLASS\(STRING\) = "([^"]*)", "([^"]*)"', text)
    if m:
        return m.group(2) or m.group(1)
    m = re.search(r'_NET_WM_NAME\(UTF8_STRING\) = "(.*)"', text)
    if m:
        return m.group(1)
    m = re.search(r'WM_NAME\(STRING\) = "(.*)"', text)
    return m.group(1) if m else ""


def motif_requests_borderless(text):
    """True when _MOTIF_WM_HINTS asks for no decorations (CSD client)."""
    m = re.search(r"_MOTIF_WM_HINTS\([^)]*\)\s*=\s*([^\n]*)", text)
    if not m:
        return False
    values = []
    for token in m.group(1).split(","):
        token = token.strip()
        if not token:
            continue
        try:
            values.append(int(token, 0))
        except ValueError:
            return False
    if len(values) < 3:
        return False
    flags, decorations = values[0], values[2]
    # MWM_HINTS_DECORATIONS(2): MWM_DECOR_ALL(1)|BORDER(2)|TITLE(8) absent.
    return (flags & 2) != 0 and (decorations & (1 | 2 | 8)) == 0


def read_meta(path):
    meta = {}
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            for line in fh:
                line = line.strip()
                if "=" in line:
                    key, _, value = line.partition("=")
                    meta[key] = value
    except OSError:
        pass
    return meta


def read_window_state(path):
    state = {}
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            for line in fh:
                line = line.strip()
                if "=" in line:
                    key, _, value = line.partition("=")
                    state[key] = value
    except OSError:
        pass
    return state


def read_stack_order(path):
    """Top-level window ids in root-children order (topmost first)."""
    order = []
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            for line in fh:
                m = re.match(r"\s+(0x[0-9a-fA-F]+)\s", line)
                if m:
                    order.append(m.group(1))
    except OSError:
        pass
    return order


def load_scenario(directory):
    meta = read_meta(os.path.join(directory, "meta.txt"))
    focused_meta = meta.get("focused_window", "").lower()
    windows = []
    win_dir = os.path.join(directory, "windows")
    if os.path.isdir(win_dir):
        for entry in sorted(os.listdir(win_dir)):
            if not entry.endswith(".xwininfo"):
                continue
            wid_file = entry[: -len(".xwininfo")]
            win = parse_xwininfo(os.path.join(win_dir, entry))
            if win is None:
                continue
            props = read_text(os.path.join(win_dir, wid_file + ".props"))
            win.name = read_props_name(props)
            win.motif_borderless = motif_requests_borderless(props)
            state = read_window_state(os.path.join(win_dir, wid_file + ".state"))
            if state:
                win.placement = state.get("placement", "tiling")
                win.focused = state.get("focused", "false").lower() == "true"
            elif focused_meta:
                # Older captures without .state still recorded active window.
                win.focused = win.wid.lower() == focused_meta
            windows.append(win)
    png = os.path.join(directory, "screen.png")
    image = Image.open(png).convert("RGB") if os.path.exists(png) else None
    stack = read_stack_order(os.path.join(directory, "root-children.txt"))
    return meta, windows, image, stack


# ---------------------------------------------------------------------------
# Checks
# ---------------------------------------------------------------------------

class Report:
    def __init__(self):
        self.rows = []  # (scenario, check, ok, detail)

    def add(self, scenario, check, ok, detail):
        self.rows.append((scenario, check, bool(ok), detail))
        return ok

    def failures(self):
        return [r for r in self.rows if not r[2]]

    def print_table(self):
        widths = [0, 0, 0]
        for row in self.rows:
            for i in range(3):
                widths[i] = max(widths[i], len(str(row[i])))
        header = ("SCENARIO", "CHECK", "RESULT", "DETAIL")
        print(f"{header[0]:<{widths[0]}}  {header[1]:<{widths[1]}}  "
              f"{header[2]:<6}  {header[3]}")
        print("-" * (widths[0] + widths[1] + 6 + 2 + 8 + len(header[3])))
        for scenario, check, ok, detail in self.rows:
            result = "PASS" if ok else "FAIL"
            print(f"{scenario:<{widths[0]}}  {check:<{widths[1]}}  "
                  f"{result:<6}  {detail}")
        total = len(self.rows)
        failed = len(self.failures())
        print("-" * (widths[0] + widths[1] + 6 + 2 + 8 + len(header[3])))
        print(f"TOTAL: {total} checks, {total - failed} PASS, {failed} FAIL")


def parked_offscreen(win):
    """Hidden-tag windows stay mapped, parked at x = -2 * outer width."""
    outer_w = win.w + 2 * win.border
    return outer_w > 0 and win.x == -2 * outer_w


def ring_fractions(win, image, occluders, border_rgb):
    """Colour statistics of the border ring between content and outer rect.

    Samples the band 1..min(2, border) pixels wide on each side. Samples that
    fall off-screen are counted as clipped; samples covered by a window
    stacked above (an occluder) are counted as hidden. Returns
    {side: [matched, sampled, hidden_or_clipped]}.
    """
    img_w, img_h = image.size
    px = image.load()
    sides = {name: [0, 0, 0] for name in ("top", "right", "bottom", "left")}
    offsets = sorted({1, min(2, win.border)}) if win.border > 0 else []
    cx, cy, cw, ch = win.content
    occluders = [o for o in occluders if o.viewable and o.w > 0 and o.h > 0]

    def covered(xx, yy):
        for o in occluders:
            ox, oy, ow, oh = o.outer
            if ox <= xx < ox + ow and oy <= yy < oy + oh:
                return True
        return False

    def sample(side, xx, yy):
        if not (0 <= xx < img_w and 0 <= yy < img_h):
            sides[side][2] += 1
            return
        if covered(xx, yy):
            sides[side][2] += 1
            return
        sides[side][1] += 1
        if px[xx, yy] == border_rgb:
            sides[side][0] += 1

    for off in offsets:
        # top / bottom bands span the content width
        for xx in range(cx, cx + cw):
            sample("top", xx, cy - off)
            sample("bottom", xx, cy + ch - 1 + off)
        # left / right bands span the content height
        for yy in range(cy, cy + ch):
            sample("left", cx - off, yy)
            sample("right", cx + cw - 1 + off, yy)
    return sides


def union_area(rects):
    """Exact union area of integer (x, y, w, h) rectangles."""
    xs = sorted({x for x, y, w, h in rects for x in (x, x + w)})
    area = 0
    for i in range(len(xs) - 1):
        x0, x1 = xs[i], xs[i + 1]
        if x1 <= x0:
            continue
        spans = sorted((y, y + h) for x, y, w, h in rects
                       if x <= x0 and x + w >= x1)
        covered = 0
        start = end = None
        for y0, y1 in spans:
            if start is None:
                start, end = y0, y1
            elif y0 > end:
                covered += end - start
                start, end = y0, y1
            elif y1 > end:
                end = y1
        if start is not None:
            covered += end - start
        area += (x1 - x0) * covered
    return area


def text_stats(image):
    """Unique colours, light-on-dark text pixels and antialias pixels."""
    colors = image.getcolors(maxcolors=1 << 21) or []

    def lum(c):
        return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]

    bg = max(colors)[1] if colors else (0, 0, 0)
    bg_lum = lum(bg)
    strong = sum(count for count, c in colors if abs(lum(c) - bg_lum) > 60)
    mid = sum(count for count, c in colors
              if 10 < abs(lum(c) - bg_lum) <= 60)
    return len(colors), strong, mid, bg


def check_scenario(directory, report, verbose=False):
    name = os.path.basename(os.path.normpath(directory))
    meta, windows, image, stack = load_scenario(directory)
    if image is None:
        report.add(name, "screen_png", False, "screen.png missing")
        return
    screen_w, screen_h = image.size
    bar_h = int(meta.get("bar_height", "33"))
    expected_visible = int(meta.get("expected_visible", "0"))
    expected_border = int(meta.get("expected_border", "3"))
    tiling = meta.get("tiling", "0") == "1"

    stack_index = {wid: i for i, wid in enumerate(stack)}
    for win in windows:
        # xwininfo -root -children lists top-most first; a window not listed
        # at all is treated as bottom-most.
        win.stack = stack_index.get(win.wid, len(stack) + 1)

    bars = [w for w in windows
            if w.override and w.viewable and w.w == screen_w and w.h == bar_h
            and w.y == 0]
    mapped = [w for w in windows if w.viewable and not w.override]
    parked = [w for w in mapped if parked_offscreen(w)]
    managed = [w for w in mapped if not parked_offscreen(w)]

    # --- bar presence -------------------------------------------------------
    report.add(name, "bar_presence", len(bars) == 1,
               f"{len(bars)} override-redirect {screen_w}x{bar_h} window(s) at y=0")

    # --- bar text -----------------------------------------------------------
    if bars:
        bar = bars[0]
        crop = image.crop((bar.x, bar.y, bar.x + bar.w, bar.y + bar.h))
        ncolors, strong, mid, bg = text_stats(crop)
        ok = ncolors > 100 and strong >= 50 and mid >= 10
        report.add(name, "bar_text", ok,
                   f"{ncolors} unique colours, {strong} text, "
                   f"{mid} antialias px (bg #{bg[0]:02x}{bg[1]:02x}{bg[2]:02x})")
    else:
        report.add(name, "bar_text", False, "no bar window to sample")

    # --- window count -------------------------------------------------------
    count_detail = (f"{len(managed)} mapped on-screen managed window(s), "
                    f"expected {expected_visible}")
    if parked:
        count_detail += f" ({len(parked)} parked off-screen for hidden tags)"
    if verbose:
        count_detail += " [" + ", ".join(w.label() for w in managed) + "]"
    report.add(name, "window_count", len(managed) == expected_visible,
               count_detail)

    # --- borders ------------------------------------------------------------
    for win in managed:
        want_border = 0 if win.motif_borderless else expected_border
        border_detail = f"border={win.border}, expected {want_border}"
        if win.motif_borderless:
            border_detail += " (client requests no decorations)"
        report.add(name, f"border_width {win.label()}",
                   win.border == want_border, border_detail)
        if win.border <= 0:
            continue
        occluders = [o for o in windows
                     if o is not win and o.stack < win.stack]
        if win.focused and win.placement == "floating":
            tone, expected_rgb, expected_hex = "float_focus", FLOAT_FOCUS_RGB, FLOAT_FOCUS_HEX
        elif win.focused:
            tone, expected_rgb, expected_hex = "tile_focus", TILE_FOCUS_RGB, TILE_FOCUS_HEX
        else:
            tone, expected_rgb, expected_hex = "normal", NORMAL_RGB, NORMAL_HEX
        sides = ring_fractions(win, image, occluders, expected_rgb)
        total_m = sum(v[0] for v in sides.values())
        total_n = sum(v[1] for v in sides.values())
        hidden = sum(v[2] for v in sides.values())
        frac = total_m / total_n if total_n else 0.0
        per_side = " ".join(
            f"{s}:{(m / n if n else 0):.0%}" for s, (m, n, _) in sides.items())
        detail = (f"{frac:.1%} of {total_n} visible ring px are {expected_hex} "
                  f"({tone}, focus={'yes' if win.focused else 'no'}, "
                  f"placement={win.placement}; {per_side})")
        if hidden:
            detail += f", {hidden} px hidden/off-screen"
        # Judge a side only when at least half of its band is visible: a
        # border covered by a floating window or clipped by the screen edge
        # says nothing about the border colour.
        bad_side = []
        for side, (m, n, _) in sides.items():
            expected_n = len({1, min(2, win.border)}) * (
                win.w if side in ("top", "bottom") else win.h)
            if n >= expected_n // 2 and m / n < 0.5:
                bad_side.append(side)
        ok = frac >= 0.5 and not bad_side
        if bad_side:
            detail += f", sides below 50%: {','.join(bad_side)}"
        report.add(name, f"border_color {win.label()}",
                   ok if win.border >= 2 else True, detail)

    # --- tiling geometry ----------------------------------------------------
    if tiling:
        worst = (0, "", "")
        for i in range(len(managed)):
            for j in range(i + 1, len(managed)):
                a, b = managed[i], managed[j]
                ax, ay, aw, ah = a.outer
                bx, by, bw, bh = b.outer
                iw = min(ax + aw, bx + bw) - max(ax, bx)
                ih = min(ay + ah, by + bh) - max(ay, by)
                area = max(0, iw) * max(0, ih)
                if area > worst[0]:
                    worst = (area, a.label(), b.label())
        report.add(name, "tiling_overlap", worst[0] == 0,
                   "no overlap" if worst[0] == 0 else
                   f"{worst[1]} overlaps {worst[2]} by {worst[0]} px^2")

        outside = []
        for win in managed:
            ox, oy, ow, oh = win.outer
            if ox < 0 or oy < bar_h or ox + ow > screen_w or oy + oh > screen_h:
                outside.append(f"{win.label()} outer=({ox},{oy} {ow}x{oh})")
        report.add(name, "work_area", not outside,
                   "all outer rects inside work area" if not outside
                   else "; ".join(outside))

        # Exact tiling fill: clipped outer rects must cover the work area.
        work_w = screen_w
        work_h = screen_h - bar_h
        work_area_px = work_w * work_h
        clipped = []
        for win in managed:
            ox, oy, ow, oh = win.outer
            x0, y0 = max(ox, 0), max(oy, bar_h)
            x1, y1 = min(ox + ow, screen_w), min(oy + oh, screen_h)
            if x1 > x0 and y1 > y0:
                clipped.append((x0, y0, x1 - x0, y1 - y0))
        covered = union_area(clipped)
        gap = work_area_px - covered
        if gap > 0:
            fill_detail = (f"outer rects cover {covered} of {work_area_px} "
                           f"work-area px ({gap} px gap)")
        elif gap < 0:
            fill_detail = (f"outer rects cover {covered} of {work_area_px} "
                           f"work-area px ({-gap} px overlap)")
        else:
            fill_detail = (f"outer rects cover all {work_area_px} work-area px")
        report.add(name, "tiling_fill", gap == 0, fill_detail)

    # --- instantmenu chooser ------------------------------------------------
    if meta.get("expected_menu", "0") == "1":
        menus = [w for w in windows
                 if w.override and w.viewable and w.name == "dmenu"]
        menu = None
        if len(menus) == 1:
            m = menus[0]
            ox, oy, ow, oh = m.outer
            inside = (ox >= 0 and oy >= bar_h and
                      ox + ow <= screen_w and oy + oh <= screen_h)
            if m.w >= 200 and m.h >= 100 and inside:
                menu = m
                report.add(name, "menu_present", True,
                           f"dmenu chooser {m.w}x{m.h} at ({m.x},{m.y}) "
                           f"border {m.border}")
            else:
                report.add(name, "menu_present", False,
                           f"dmenu chooser {m.w}x{m.h} at ({m.x},{m.y}) "
                           f"outer ({ox},{oy} {ow}x{oh}) not a usable in-screen menu")
        else:
            report.add(name, "menu_present", False,
                       f"{len(menus)} dmenu override-redirect menu window(s)")
        if menu is not None:
            ox, oy, ow, oh = menu.outer
            crop = image.crop((max(ox, 0), max(oy, 0),
                               min(ox + ow, screen_w), min(oy + oh, screen_h)))
            ncolors, strong, mid, bg = text_stats(crop)
            ok = ncolors > 100 and strong >= 50 and mid >= 10
            report.add(name, "menu_text", ok,
                       f"{ncolors} unique colours, {strong} text, "
                       f"{mid} antialias px (bg #{bg[0]:02x}{bg[1]:02x}{bg[2]:02x})")
        else:
            report.add(name, "menu_text", False, "no menu window to sample")


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

def scenario_dirs(root):
    if os.path.exists(os.path.join(root, "meta.txt")) or \
            os.path.exists(os.path.join(root, "screen.png")):
        return [root]
    out = []
    for entry in sorted(os.listdir(root)):
        directory = os.path.join(root, entry)
        if os.path.isdir(directory) and (
                os.path.exists(os.path.join(directory, "meta.txt"))
                or os.path.exists(os.path.join(directory, "screen.png"))):
            out.append(directory)
    return out


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("root", help="scenario directory or parent of scenario directories")
    parser.add_argument("--only", action="append", default=[],
                        help="only analyze scenarios with this name (repeatable)")
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args(argv)

    dirs = scenario_dirs(args.root)
    if not dirs:
        sys.stderr.write(f"analyze_screenshots: no scenario directories under {args.root}\n")
        return 2
    report = Report()
    for directory in dirs:
        if args.only and os.path.basename(os.path.normpath(directory)) not in args.only:
            continue
        check_scenario(directory, report, verbose=args.verbose)
    report.print_table()
    return 1 if report.failures() else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
