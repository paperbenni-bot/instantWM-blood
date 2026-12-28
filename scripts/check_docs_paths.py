#!/usr/bin/env python3
"""Check live documentation links and reject references to moved docs folders.

The dated audits/notes/history trees live under docs/archive/. References to
their old paths from live docs or production code are drift, not history.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LINK_RE = re.compile(r"!?\[[^\]]*\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
OLD_PATH_RE = re.compile(r"\bdocs/(?:audits|notes|history)/|docs/CODEMAP\.md")
ARCHIVE_PREFIX = ("docs", "archive")


def live_docs():
    for path in sorted(ROOT.rglob("*.md")):
        rel = path.relative_to(ROOT)
        if ".git" in rel.parts or ".blood" in rel.parts:
            continue
        if rel.parts[:2] == ARCHIVE_PREFIX:
            continue
        yield path


def live_sources():
    for path in ROOT.rglob("*"):
        if not path.is_file() or path.suffix not in {".md", ".blood", ".h", ".c", ".py", ".sh"}:
            continue
        rel = path.relative_to(ROOT)
        if ".git" in rel.parts or ".blood" in rel.parts:
            continue
        if rel.parts[:2] == ARCHIVE_PREFIX:
            continue
        yield path


def main():
    errors = []
    docs = list(live_docs())
    for doc in docs:
        text = doc.read_text()
        for match in LINK_RE.finditer(text):
            target = match.group(1)
            if target.startswith(("#", "http://", "https://", "mailto:")):
                continue
            target = target.split("#", 1)[0]
            if not target:
                continue
            dest = (doc.parent / target).resolve()
            try:
                dest.relative_to(ROOT)
            except ValueError:
                continue  # sibling repository/manual links are outside this checkout
            if not dest.exists():
                errors.append(f"{doc.relative_to(ROOT)}: broken link: {target}")
    for path in live_sources():
        text = path.read_text()
        for match in OLD_PATH_RE.finditer(text):
            line = text.count("\n", 0, match.start()) + 1
            errors.append(
                f"{path.relative_to(ROOT)}:{line}: stale pre-archive docs path "
                f"'{match.group(0)}' (use docs/archive/... or a live doc)"
            )
    if errors:
        for error in errors:
            print(error, file=sys.stderr)
        return 1
    print(f"ok docs paths: {len(docs)} live docs and source references")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
