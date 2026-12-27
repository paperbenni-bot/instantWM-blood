#!/usr/bin/env python3
"""Count tracked native files and report explicit unsafe Blood operations."""
from collections import Counter
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def category(path):
    if path.name.endswith(("-protocol.h", "-protocol.c")) or path.stem == "wayland_protocols":
        return "Generated protocols"
    if path.name.endswith(("-generated.c", "_generated.c")):
        return "Generated glue"
    if path.stem.endswith("_tests") or "test_clients" in path.parts or "scripts" in path.parts:
        return "Tests and tools"
    return "Host headers" if path.suffix == ".h" else "Host implementations"


def main():
    files, lines = Counter(), Counter()
    unsafe = []
    paths = subprocess.check_output(
        ["git", "ls-files", "-z", "--", "*.c", "*.h", "*.blood"], cwd=ROOT
    ).decode().split("\0")
    for name in filter(None, paths):
        path = ROOT / name
        if not path.exists():
            continue
        data = path.read_bytes()
        if path.suffix == ".blood":
            for i, line in enumerate(data.splitlines(), 1):
                if b"std.Unsafe" in line:
                    unsafe.append(f"{name}:{i}")
            continue
        group = category(path.relative_to(ROOT))
        files[group] += 1
        lines[group] += len(data.splitlines())
    for group in sorted(files):
        print(f"{group:24} {files[group]:3} files {lines[group]:7,} lines")
    print(f"Explicit std.Unsafe references: {len(unsafe)}")
    for location in unsafe:
        print(location)


if __name__ == "__main__":
    main()
