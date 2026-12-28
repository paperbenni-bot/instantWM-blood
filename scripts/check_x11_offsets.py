#!/usr/bin/env python3
"""Check backend/x11/x11_input_host.blood's raw WmHost offsets against x11_host.h asserts."""
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "instantwm/x11_host.h"
SOURCE = ROOT / "instantwm/backend/x11/x11_input_host.blood"


def main():
    header = HEADER.read_text()
    expected = {
        field: int(value)
        for field, value in re.findall(
            r'_Static_assert\(offsetof\(WmHost,\s*(\w+)\)\s*==\s*(\d+)', header
        )
    }
    source = SOURCE.read_text()
    constants = {
        name: int(value)
        for name, value in re.findall(
            r'const\s+WMHOST_(\w+)_OFFSET:\s*u64\s*=\s*(\d+)u64', source
        )
    }
    errors = []
    for name, value in sorted(constants.items()):
        field = name.lower()
        if field not in expected:
            errors.append(f"x11_host.h has no WmHost offset assert for {field}")
        elif expected[field] != value:
            errors.append(
                f"WMHOST_{name}_OFFSET={value} disagrees with header offsetof({field})={expected[field]}"
            )
    if not constants:
        errors.append("no WMHOST_*_OFFSET constants found")
    if errors:
        for error in errors:
            print(error)
        return 1
    print(f"ok x11 host offsets: {len(constants)} WmHost fields match")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
