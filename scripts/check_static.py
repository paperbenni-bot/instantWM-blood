#!/usr/bin/env python3
"""Run the repository's static consistency checks.

These checks catch drift between generated ABI/event bindings and their C/XML
sources, backend conformance matrix mismatches, and test-boundary/inventory
violations. They do not need a display or a Blood build.
"""
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
COMMANDS = [
    ["python3", "scripts/check_test_boundaries.py"],
    ["python3", "scripts/test_boundaries_test.py"],
    ["python3", "scripts/check_package_layout.py"],
    ["python3", "scripts/package_layout_test.py"],
    ["python3", "scripts/check_backend_conformance.py"],
    ["python3", "scripts/generate_host_fields.py", "--check"],
    ["python3", "scripts/generate_wmwl_state.py", "--check"],
    ["python3", "scripts/generate_wayland_events.py", "--check"],
    ["python3", "scripts/generate_keysym_lookup.py", "--check"],
    ["python3", "scripts/check_wayland_protocols.py"],
    ["python3", "scripts/check_x11_offsets.py"],
    ["python3", "scripts/check_docs_paths.py"],
]


def main() -> int:
    for command in COMMANDS:
        print(f"+ {' '.join(command)}", flush=True)
        result = subprocess.run(command, cwd=ROOT)
        if result.returncode != 0:
            return result.returncode
    # Shell/python syntax sanity for the helper scripts themselves.
    for script in sorted((ROOT / "scripts").glob("*.sh")):
        result = subprocess.run(["bash", "-n", str(script)], cwd=ROOT)
        if result.returncode != 0:
            return result.returncode
    result = subprocess.run(
        [sys.executable, "-m", "py_compile", *map(str, sorted((ROOT / "scripts").glob("*.py")))],
        cwd=ROOT,
    )
    return result.returncode


if __name__ == "__main__":
    sys.exit(main())
