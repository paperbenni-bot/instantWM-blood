#!/usr/bin/env python3
"""Check that test-only C clients and @c_fn hooks stay out of production.

The production instantwm package must not compile native test clients
(`*_tests.c`); they live in the workspace `testclients` test_deps package.
Test-only `@c_fn` adapters live in `*_test_hooks.blood` files assigned to a
`.Test` batch so release builds skip them. Batch globs are checked with the
workspace-root-relative matching rules documented in `blood guide packages`.
"""
import fnmatch
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
INSTANTWM = ROOT / "instantwm"
PKG = INSTANTWM / "package.blood"
TEST_PKG = ROOT / "testclients/package.blood"
WORKSPACE = ROOT / "workspace.blood"

FORBIDDEN_HOOK_PREFIXES = ("wmwl_test_", "wm_test_", "drm_lease_test_", "wmwl_lease_host_test_")


def string_list(text):
    return re.findall(r'"([^"]+)"', text)


def link_lists(path, field):
    entries = []
    for link in blocks(path.read_text(), r"\bLink\s*\{"):
        match = re.search(r"\b" + re.escape(field) + r":\s*\[(.*?)\]", link, re.S)
        if match:
            target = re.search(r'\btarget:\s*"([^"]+)"', link)
            entries.append((target[1] if target else None, string_list(match[1])))
    if not entries:
        raise SystemExit(f"{path}: no {field} list")
    return entries


def parse_c_sources(path):
    return [src for _, sources in link_lists(path, "c_sources") for src in sources]


def blocks(text, pattern):
    out = []
    for match in re.finditer(pattern, text):
        depth = 0
        end = None
        for token in re.finditer(r'"(?:\\.|[^"\\])*"|[{}]', text[match.start():]):
            if token[0] == "{":
                depth += 1
            elif token[0] == "}":
                depth -= 1
                if depth == 0:
                    end = match.start() + token.end()
                    break
        if end is None:
            raise SystemExit(f"unclosed block for {match[0]}")
        out.append(text[match.start():end])
    return out


def parse_batches(path):
    text = path.read_text()
    batches = []
    for block in blocks(text, r"\bBatch\s*\{"):
        name = re.search(r'\bname:\s*"([^"]+)"', block)
        marks = re.search(r"\bmarks:\s*\[(.*?)\]", block)
        include = re.search(r"\binclude:\s*\[(.*?)\]", block)
        exclude = re.search(r"\bexclude:\s*\[(.*?)\]", block)
        if not name or not include:
            raise SystemExit(f"{path}: malformed batch {block[:60]!r}")
        batches.append({
            "name": name.group(1),
            "marks": set(re.findall(r"\.(\w+)", marks.group(1))) if marks else set(),
            "include": string_list(include.group(1)),
            "exclude": string_list(exclude.group(1)) if exclude else [],
        })
    if not batches:
        raise SystemExit(f"{path}: no Batch entries")
    return batches


def matches(path, patterns):
    return any(fnmatch.fnmatchcase(path, pattern) for pattern in patterns)


def owning_batch(batches, path):
    for batch in batches:
        if matches(path, batch["include"]) and not matches(path, batch["exclude"]):
            return batch
    return None


def check():
    errors = []
    produced = parse_c_sources(PKG)
    test_sources = parse_c_sources(TEST_PKG)
    if any(name.endswith("_tests.c") for name in produced):
        errors.append("instantwm/package.blood c_sources still compiles *_tests.c")
    if len(produced) != len(set(produced)):
        errors.append("instantwm c_sources contains duplicates")
    for name in produced:
        if not (INSTANTWM / name).is_file():
            errors.append(f"instantwm c_sources missing file: {name}")
    if list(INSTANTWM.glob("*_tests.c")):
        errors.append("instantwm/*_tests.c still exists; move test clients to testclients/")
    disk_tests = sorted(p.name for p in (ROOT / "testclients").glob("*_tests.c"))
    if not disk_tests:
        errors.append("testclients/ has no *_tests.c files")
    if sorted(test_sources) != disk_tests:
        errors.append(
            "testclients/package.blood c_sources do not match testclients/*_tests.c: "
            f"listed={sorted(test_sources)} disk={disk_tests}"
        )
    for field in ("include_dirs", "c_flags", "libs"):
        if link_lists(PKG, field) != link_lists(TEST_PKG, field):
            errors.append(
                f"instantwm and testclients package.blood {field} lists diverge"
            )
    workspace = WORKSPACE.read_text()
    members = re.search(r"\bmembers:\s*\[(.*?)\]", workspace, re.S)
    if not members or "testclients" not in string_list(members.group(1)):
        errors.append('workspace.blood members must include "testclients"')
    batches = parse_batches(PKG)
    all_blood = [p.relative_to(ROOT).as_posix() for p in INSTANTWM.rglob("*.blood")
                 if ".blood" not in p.parts]
    for rel in all_blood:
        batch = owning_batch(batches, rel)
        is_test = rel.endswith("_tests.blood")
        is_hook = rel.endswith("_test_hooks.blood")
        if is_hook and (batch is None or batch["name"] != "test_hooks"
                        or "Test" not in batch["marks"]):
            landed = "no batch" if batch is None else f"batch {batch['name']!r}"
            errors.append(f"{rel}: test hook file landed in {landed}")
            continue
        if is_test and (batch is None or batch["name"] != "tests"
                        or "Test" not in batch["marks"]):
            landed = "no batch" if batch is None else f"batch {batch['name']!r}"
            errors.append(f"{rel}: test file landed in {landed}")
            continue
        if batch is None:
            errors.append(f"{rel}: no batch matches source file")
            continue
        if not is_test and not is_hook and "Test" in batch["marks"]:
            errors.append(f"{rel}: production file landed in test batch {batch['name']!r}")
    hook_defs = {}
    for path in sorted(INSTANTWM.rglob("*_test_hooks.blood")):
        if ".blood" in path.parts:
            continue
        text = path.read_text()
        defs = re.findall(r'@c_fn\("([^"]+)"\)', text)
        if not defs:
            errors.append(f"{path.relative_to(ROOT)}: test hook file has no @c_fn hooks")
        for symbol in defs:
            hook_defs.setdefault(symbol, []).append(path.relative_to(ROOT).as_posix())
    for symbol, files in sorted(hook_defs.items()):
        if len(files) > 1:
            errors.append(f"duplicate test hook {symbol}: {files}")
    for path in sorted(INSTANTWM.rglob("*.blood")):
        if ".blood" in path.parts or path.name.endswith("_test_hooks.blood"):
            continue
        text = path.read_text()
        for symbol in re.findall(r'@c_fn\("([^"]+)"\)', text):
            if symbol in hook_defs:
                errors.append(
                    f"{path.relative_to(ROOT)}: test hook {symbol} also declared in {hook_defs[symbol]}"
                )
            if symbol.startswith(FORBIDDEN_HOOK_PREFIXES):
                errors.append(
                    f"{path.relative_to(ROOT)}: test-only hook {symbol} belongs in a *_test_hooks.blood file"
                )
    return errors


if __name__ == "__main__":
    problems = check()
    for message in problems:
        print(message, file=sys.stderr)
    if problems:
        sys.exit(1)
    print("ok package layout: test clients isolated and test hooks gated")
