#!/usr/bin/env python3
"""Regenerate the bucketed keysym lookup from the single keysym_table list.

The complete XKB name/value table is the source of truth in
`instantwm/config/keysym_table.blood`; this script derives the first-byte
bucketed `keysym_lookup_lower` function so the two copies cannot drift.
"""
import argparse
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TARGET = ROOT / "instantwm/config/keysym_table.blood"
LOOKUP_MARKER = "/// Fast case-insensitive lookup for an already-lowercased keysym name,"


def build(text):
    if LOOKUP_MARKER not in text:
        raise SystemExit(f"{TARGET}: lookup marker not found")
    head = text.split(LOOKUP_MARKER, 1)[0].rstrip() + "\n\n"
    table_part = head.split("pub fn keysym_lookup_lower")[0]
    entries = re.findall(r'\("([^"]+)", (\d+)u32\)', table_part)
    if not entries:
        raise SystemExit(f"{TARGET}: no keysym_table entries found")
    buckets = {}
    for name, value in entries:
        buckets.setdefault(ord(name[0]), []).append((name, int(value)))
    lines = [
        LOOKUP_MARKER,
        "/// bucketed by first byte so config decoding does not rebuild the table per key.",
        "pub fn keysym_lookup_lower(name: str) -> Option<u32> {",
        "    let b: [u8] = name",
        "    if b.len == 0 { return Option<u32>.None }",
        "    match b[0] {",
    ]
    for byte in sorted(buckets):
        lines.append(f"        {byte}u8 => {{")
        for entry_name, value in buckets[byte]:
            lines.append(
                f'            if name == "{entry_name}" {{ return Option<u32>.Some({value}u32) }}'
            )
        lines.append("        }")
    lines.append("        _ => {}")
    lines.append("    }")
    lines.append("    Option<u32>.None")
    lines.append("}")
    return head + "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    text = TARGET.read_text()
    generated = build(text)
    if args.check:
        if generated != text:
            raise SystemExit(f"stale keysym lookup in {TARGET}; run scripts/generate_keysym_lookup.py")
    else:
        TARGET.write_text(generated)


if __name__ == "__main__":
    main()
