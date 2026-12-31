#!/usr/bin/env python3
"""Drive a terminal at fixed deadlines or summarize one client's Wayland trace."""

import argparse
import collections
import math
import re
import statistics
import sys
import time


def clock(log):
    time.sleep(7)  # let the initial configure and shader compilation settle
    print("\033[2J\033[H\033[?25lQA STATIC TERMINAL GLYPHS: ABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789")
    print("Fixed text; moving counter is deliberately local-only.")
    print("counter,guest_mono_ns", file=log)
    start = time.monotonic()
    try:
        for n in range(1, 101):
            time.sleep(max(0, start + (n - 1) * .3 - time.monotonic()))
            print(n, time.monotonic_ns(), sep=",", file=log, flush=True)
            cells = "".join(
                "\033[48;2;230;45;70m    " if n & (1 << bit) else "\033[48;2;35;190;225m    "
                for bit in reversed(range(8))
            )
            print(f"\033[8;1H\033[2K\033[1;36m{n:03} \033[0m{cells}\033[0m", end="", flush=True)
    finally:
        print("\033[10;1H\033[?25hDone.", flush=True)
    time.sleep(2)


# Use arrival timestamps throughout. wl_callback.done's payload can have
# a different epoch, and sync callbacks share the frame callback namespace.
EVENT = re.compile(
    r"\[\s*([\d.]+)\]\s*(?:->\s*)?(wl_surface|wl_callback)[@#](\d+)\."
    r"(damage_buffer|frame|commit|done|destroy)\(([^)]*)\)"
)


def frames(lines, row):
    damage = collections.defaultdict(set)
    requests = collections.defaultdict(list)
    pending = {}
    for line in lines:
        match = EVENT.search(line)
        if not match:
            continue
        stamp, kind, obj, event, args = match.groups()
        if kind == "wl_callback":
            if event == "done" and obj in pending:
                yield pending.pop(obj), float(stamp)
        elif event == "damage_buffer":
            damage[obj].add(tuple(map(int, args.split(","))))
        elif event == "frame":
            callback = re.search(r"wl_callback[@#](\d+)", args)
            if callback:
                requests[obj].append(callback[1])
        elif event in ("commit", "destroy"):
            rects = damage.pop(obj, set())
            callbacks = requests.pop(obj, [])
            if event == "commit" and (row is None or row in rects):
                for callback in callbacks:
                    pending[callback] = float(stamp)


def report(lines, row):
    samples = list(frames(lines, row))
    if not samples:
        sys.exit("No paired frame callbacks found. Check the damage rectangle and client log.")
    delays = sorted(end - start for start, end in samples)
    gaps = [b[1] - a[1] for a, b in zip(samples, samples[1:])]
    if min(delays) < 0 or min(gaps, default=0) < 0:
        sys.exit("Trace timestamps went backwards. Use a single run without clock wrap.")
    print(f"paired={len(delays)} median_ms={statistics.median(delays):.3f} "
          f"p95_ms={delays[math.ceil(.95 * len(delays)) - 1]:.3f} "
          f"max_ms={max(delays):.3f} max_gap_ms={max(gaps, default=0):.3f}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--write", type=argparse.FileType("x"), metavar="NEW_CSV")
    action.add_argument("--trace", type=argparse.FileType("r", errors="replace"), metavar="CLIENT_LOG")
    parser.add_argument("--damage", type=int, nargs=4, metavar=("X", "Y", "W", "H"))
    args = parser.parse_args()
    if args.write:
        clock(args.write)
    else:
        report(args.trace, tuple(args.damage) if args.damage else None)
