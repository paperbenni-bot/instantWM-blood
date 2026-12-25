#!/usr/bin/env python3
"""Check the Backend service contract against production providers.

`pub service Backend` in instantwm/runtime/backend.blood allows default bodies
so test doubles stay small. That also makes a missing production override
invisible to `blood check`. This script parses the service declaration, the
production Backend layers, and the machine-checked matrix in
docs/BACKEND-CONFORMANCE.md, failing on any drift:

  - a service method with a default body that is not classified in the matrix;
  - a method classified `impl` whose stack has no layer overriding it;
  - a method classified `noop` whose stack does override it (matrix drift);
  - an extra/stale method row in the matrix.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SERVICE = ROOT / "instantwm/runtime/backend.blood"
MATRIX = ROOT / "docs/BACKEND-CONFORMANCE.md"

STACKS = {
    "X11": ["instantwm/backend/x11_backend.blood"],
    "Nested": [
        "instantwm/backend/wayland_backend.blood",
        "instantwm/backend/wayland_input_policy.blood",
        "instantwm/backend/wayland.blood",
    ],
    "DRM": [
        "instantwm/wayland_drm.blood",
        "instantwm/backend/wayland_input_policy.blood",
        "instantwm/backend/wayland.blood",
    ],
}

METHOD_RE = re.compile(r"^\s*fn ([a-z_][a-z0-9_]*)\(")
LAYER_RE = re.compile(r"^pub layer (\w+)\([^)]*\): Backend\b")


def strip_comment(line: str) -> str:
    return line.split("//", 1)[0]


def parse_service() -> tuple[set[str], set[str]]:
    text = SERVICE.read_text().splitlines()
    start = next(i for i, l in enumerate(text) if l.startswith("pub service Backend {"))
    depth = 0
    methods: dict[str, str] = {}
    current: str | None = None
    for line in text[start:]:
        clean = strip_comment(line)
        m = METHOD_RE.match(clean)
        if m:
            current = m.group(1)
            methods[current] = ""
        if current is not None:
            methods[current] += clean + "\n"
        depth += clean.count("{") - clean.count("}")
        if depth == 0 and current is not None:
            break
    required = {name for name, body in methods.items() if "{" not in body}
    defaulted = set(methods) - required
    return required, defaulted


def parse_layers(paths: list[str]) -> dict[str, set[str]]:
    out: dict[str, set[str]] = {}
    for rel in paths:
        lines = (ROOT / rel).read_text().splitlines()
        for i, line in enumerate(lines):
            lm = LAYER_RE.match(line)
            if not lm:
                continue
            name = lm.group(1)
            found: set[str] = set()
            depth = 0
            for body_line in lines[i:]:
                clean = strip_comment(body_line)
                fm = METHOD_RE.match(clean)
                if fm and depth >= 1:
                    found.add(fm.group(1))
                depth += clean.count("{") - clean.count("}")
                if depth == 0 and body_line is not line:
                    break
            out[name] = found
    return out


def parse_matrix() -> dict[str, dict[str, tuple[str, str]]]:
    rows: dict[str, dict[str, tuple[str, str]]] = {}
    for line in MATRIX.read_text().splitlines():
        if not line.startswith("|"):
            continue
        parts = [p.strip() for p in line.strip().strip("|").split("|")]
        if len(parts) != 4 or not re.fullmatch(r"[a-z_][a-z0-9_]*", parts[0]):
            continue
        method = parts[0]
        rows[method] = {}
        for stack, cell in zip(STACKS, parts[1:]):
            mm = re.fullmatch(r"(impl|noop)(?:\s*:\s*(.+))?", cell)
            if not mm:
                raise SystemExit(f"bad matrix cell for {method}/{stack}: {cell!r}")
            status, reason = mm.group(1), mm.group(2) or ""
            if status == "noop" and not reason:
                raise SystemExit(f"missing noop reason for {method}/{stack}")
            rows[method][stack] = (status, reason)
    return rows


def main() -> int:
    required, defaulted = parse_service()
    layers = parse_layers([p for paths in STACKS.values() for p in paths])
    # WaylandBackendPolicy lives in wayland.blood; its layer name is the file stem,
    # while WaylandBackend lives in wayland_backend.blood. Map layer names
    # explicitly to avoid relying on filename/layer-name coincidence.
    by_stack = {
        "X11": layers.get("X11Backend", set()),
        "Nested": (
            layers.get("WaylandBackend", set())
            | layers.get("WaylandInputPolicy", set())
            | layers.get("WaylandBackendPolicy", set())
        ),
        "DRM": (
            layers.get("WaylandDrmBackend", set())
            | layers.get("WaylandInputPolicy", set())
            | layers.get("WaylandBackendPolicy", set())
        ),
    }
    rows = parse_matrix()
    errors: list[str] = []
    for method in sorted(set(rows) - (required | defaulted)):
        errors.append(f"stale matrix row: {method}")
    for method in sorted(required):
        if method not in rows:
            errors.append(f"required method missing from matrix: {method}")
            continue
        for stack in STACKS:
            status, _ = rows[method][stack]
            implemented = method in by_stack[stack]
            if status != "impl" or not implemented:
                errors.append(f"{method}/{stack}: required method must be impl")
    for method in sorted(defaulted):
        if method not in rows:
            errors.append(f"defaulted method not classified in matrix: {method}")
            continue
        for stack in STACKS:
            status, _ = rows[method][stack]
            implemented = method in by_stack[stack]
            if status == "impl" and not implemented:
                errors.append(f"{method}/{stack}: classified impl but no layer overrides it")
            if status == "noop" and implemented:
                errors.append(f"{method}/{stack}: classified noop but a layer overrides it")
    if errors:
        for err in errors:
            print(f"FAIL {err}", file=sys.stderr)
        return 1
    print(f"ok backend conformance: {len(required | defaulted)} methods x {len(STACKS)} stacks")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
