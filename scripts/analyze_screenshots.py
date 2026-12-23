#!/usr/bin/env python3
"""Analyze screenshot scenario directories produced by capture_scenarios.sh.

Every scenario directory contains:
  screen.png          full-screen capture (import -window root)
  root-children.txt   xwininfo -root -children (stacking order, bottom -> top)
  windows/*.xwininfo  one xwininfo dump per top-level window
  windows/*.props     WM_CLASS / WM_NAME for identification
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
  window_count   number of mapped managed clients == expected_visible
  border_width   every mapped client's border width == expected_border
  border_color   for windows with a border >= 2: >=50% of the visible ring
                 pixels (the band between content and outer rect) are the
                 theme border colour 0x89B4FA, checked on all four sides.
                 Pixels covered by a window stacked above are not judged.
  tiling_overlap tiling scenarios only: outer rects of managed clients do
                 not overlap pairwise
  work_area      tiling scenarios only: every outer rect lies inside the
                 screen minus the bar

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

BORDER_RGB = (0x89, 0xB4, 0xFA)
BORDER_HEX = "0x89B4FA"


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


def read_props_name(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            text = fh.read()
    except OSError:
        return ""
    # WM_CLASS(STRING) = "instance", "Class"
    m = re.search(r'WM_CLASS\(STRING\) = "([^"]*)", "([^"]*)"', text)
    if m:
        return m.group(2) or m.group(1)
    m = re.search(r'_NET_WM_NAME\(UTF8_STRING\) = "(.*)"', text)
    if m:
        return m.group(1)
    m = re.search(r'WM_NAME\(STRING\) = "(.*)"', text)
    return m.group(1) if m else ""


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


def read_stack_order(path):
    """Top-level window ids in stacking order, bottom first (QueryTree order)."""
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
    windows = []
    win_dir = os.path.join(directory, "windows")
    if os.path.isdir(win_dir):
        for entry in sorted(os.listdir(win_dir)):
            if not entry.endswith(".xwininfo"):
                continue
            win = parse_xwininfo(os.path.join(win_dir, entry))
            if win is None:
                continue
            props = os.path.join(win_dir, entry[: -len(".xwininfo")] + ".props")
            win.name = read_props_name(props)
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


def ring_fractions(win, image, occluders):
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
        if px[xx, yy] == BORDER_RGB:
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
    managed = [w for w in windows if w.viewable and not w.override]

    # --- bar presence -------------------------------------------------------
    report.add(name, "bar_presence", len(bars) == 1,
               f"{len(bars)} override-redirect {screen_w}x{bar_h} window(s) at y=0")

    # --- bar text -----------------------------------------------------------
    if bars:
        bar = bars[0]
        crop = image.crop((bar.x, bar.y, bar.x + bar.w, bar.y + bar.h))
        colors = crop.getcolors(maxcolors=1 << 21) or []

        def lum(c):
            return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]

        bg = max(colors)[1] if colors else (0, 0, 0)
        bg_lum = lum(bg)
        strong = sum(count for count, c in colors if abs(lum(c) - bg_lum) > 60)
        mid = sum(count for count, c in colors
                  if 10 < abs(lum(c) - bg_lum) <= 60)
        ok = len(colors) > 100 and strong >= 50 and mid >= 10
        report.add(name, "bar_text", ok,
                   f"{len(colors)} unique colours, {strong} text, "
                   f"{mid} antialias px (bg #{bg[0]:02x}{bg[1]:02x}{bg[2]:02x})")
    else:
        report.add(name, "bar_text", False, "no bar window to sample")

    # --- window count -------------------------------------------------------
    report.add(name, "window_count", len(managed) == expected_visible,
               f"{len(managed)} mapped managed window(s), expected {expected_visible}"
               + (" [" + ", ".join(w.label() for w in managed) + "]" if verbose else ""))

    # --- borders ------------------------------------------------------------
    for win in managed:
        report.add(name, f"border_width {win.label()}",
                   win.border == expected_border,
                   f"border={win.border}, expected {expected_border}")
        if win.border <= 0:
            continue
        occluders = [o for o in windows
                     if o is not win and o.stack < win.stack]
        sides = ring_fractions(win, image, occluders)
        total_m = sum(v[0] for v in sides.values())
        total_n = sum(v[1] for v in sides.values())
        hidden = sum(v[2] for v in sides.values())
        frac = total_m / total_n if total_n else 0.0
        per_side = " ".join(
            f"{s}:{(m / n if n else 0):.0%}" for s, (m, n, _) in sides.items())
        detail = f"{frac:.1%} of {total_n} visible ring px are {BORDER_HEX} ({per_side})"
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
