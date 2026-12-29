#!/usr/bin/env python3
"""Check Blood test classification and the verification coverage inventory."""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TAG = '@tag("integration")'
# Match the repository's top-level Blood declarations. Ignore string data
# (including shell scripts and input fixtures) and comments when scanning code.
LITERAL = re.compile(r'//[^\n]*|"""[\s\S]*?"""|"(?:\\.|[^"\\])*"')
TEST = re.compile(r'^[ \t]*([ \t]*@\w+\([^\n]*\)\s*)*test\s+"([^"\n]+)"', re.M)
PROVIDE = re.compile(r'\bprovide\s*\{([^{}]*)\}')
FORBIDDEN = re.compile(r'\b(?:(?:PortalNotifications|ApplicationLaunch|SessionBus)\.Desktop|'
                       r'DbusHost\.open\s*\(|apply_effects\s*\()')


def body(text, start):
    depth = 0
    for token in re.finditer(LITERAL.pattern + r'|[{}]', text[start:]):
        if token[0] == '{':
            depth += 1
        elif token[0] == '}':
            depth -= 1
            if depth == 0:
                return start + token.end()
    raise ValueError(f'unclosed test at {start}')


def check():
    errors = []
    total = tagged = native = vm = 0
    models = set()
    explored = set()
    files = [p for package in ('instantwm', 'ctl') for p in (ROOT / package).rglob('*.blood') if p.is_file() and '.blood' not in p.parts]
    sources = {p: p.read_text() for p in files}
    live = {'std.sys.Host', 'std.sys.Fs.Host', 'std.sys.Process.Host'}
    for source in sources.values():
        live.update(re.findall(r'\bextern service (\w+)', source))
    for path, source in sources.items():
        relative = path.relative_to(ROOT)
        code = LITERAL.sub('', source)
        models.update(re.findall(r'impl\s+verify\.Model<[^>]+>\s+for\s+(\w+)', code))
        # Keep the proof, exhaustion check and reachability assertion in
        # the same test or helper, so deleting a proof is visible in review.
        for section in re.split(r'(?m)^(?:test |(?:(?:pub|priv) )?fn )', code):
            for model in re.findall(r'verify\.spec<([\w]+),', section):
                if not all(token in section for token in ('.explore(', '.is_exhausted()', '.states_len()')):
                    errors.append(f'{relative}: missing exploration or reachability check for {model}')
                explored.add(model)
        test_file = path.name.endswith('_tests.blood')
        if test_file and (bad := FORBIDDEN.search(code)):
            errors.append(f'{relative}: desktop access {bad[0]} in test source')
        previous = 0
        helpers = []
        literal_spans = [(m.start(), m.end()) for m in LITERAL.finditer(source)]
        for match in TEST.finditer(source):
            if any(start <= match.start() < end for start, end in literal_spans):
                continue
            total += 1
            helpers.append(source[previous:match.start()])
            previous = body(source, match.end())
            opening = source.find('{', match.end())
            raw_body = LITERAL.sub('', source[opening + 1:previous - 1])
            if not raw_body.strip():
                errors.append(f'{relative}:{match[2]} has an empty test body')
            block = LITERAL.sub('', source[match.end():previous])
            providers = {name for group in PROVIDE.findall(block)
                         for name in re.findall(r'[\w.]+', group)}
            integration = TAG in match[0]
            native_only = '@tag("native")' in match[0]
            vm_only = '@tag("vm")' in match[0]
            if sum((integration, native_only, vm_only)) > 1:
                errors.append(f'{relative}:{match[2]} conflicting engine tags')
            tagged += integration
            native += native_only
            vm += vm_only
            if providers & live and not integration:
                errors.append(f'{relative}:{match[2]} needs {TAG} for {sorted(providers & live)}')
            if not test_file and FORBIDDEN.search(block):
                errors.append(f'{relative}:{match[2]} uses desktop effects')
        if test_file:
            helpers.append(source[previous:])
            for group in PROVIDE.findall(LITERAL.sub('', ''.join(helpers))):
                if live.intersection(re.findall(r'[\w.]+', group)):
                    errors.append(f'{relative}: move live provider from helper to tagged test')
    if models != explored:
        errors.append(f'missing or unmatched model exploration: {sorted(models ^ explored)}')
    documented = set(re.findall(r'^\| `(\w+)` \|', (ROOT / 'docs/TESTING.md').read_text(), re.M))
    if models != documented:
        errors.append(f'update verification inventory for {sorted(models ^ documented)}')
    print(f'{total} tests, {tagged} integration, {native} native-only unit, '
          f'{vm} VM-only, {len(models)} verification models')
    return errors


if __name__ == '__main__':
    problems = check()
    for message in problems:
        print(message, file=sys.stderr)
    sys.exit(bool(problems))
