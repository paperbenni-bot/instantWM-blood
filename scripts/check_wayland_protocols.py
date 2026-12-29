#!/usr/bin/env python3
"""Compare compiled Wayland message descriptors with independent XML schemas."""
import json
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path

HERE = Path(__file__).resolve().parent
HOST = HERE.parent / "instantwm"
PROTOCOLS = HOST / "protocols"
PROBE = r"""
#include <stdio.h>
#include <string.h>
#include <wayland-util.h>

static void dump(const struct wl_interface *iface) {
    printf("%s %d\n", iface->name, iface->version);
    for (int event = 0; event <= 1; event++) {
        const struct wl_message *messages = event ? iface->events : iface->methods;
        int count = event ? iface->event_count : iface->method_count;
        for (int i = 0; i < count; i++) {
            const struct wl_message *m = messages + i;
            printf(" %c%d %s %s", event ? 'E' : 'R', i, m->name, m->signature);
            int arg = 0;
            for (const char *p = m->signature; *p; p++) {
                if (!strchr("iufsonah", *p)) continue;
                if (*p == 'n' || *p == 'o')
                    printf(" %s", m->types && m->types[arg] ? m->types[arg]->name : "-");
                arg++;
            }
            puts("");
        }
    }
}
"""


def compiled():
    sources = sorted(PROTOCOLS.glob("*-protocol.c")) + [PROTOCOLS / "wayland_protocols.c"]
    names = [name for source in sources for name in re.findall(
        r"const struct wl_interface\s+(\w+)_interface\s*=\s*\{", source.read_text())]
    if not names:
        sys.exit("No protocol descriptors found")
    with tempfile.TemporaryDirectory() as tmp:
        probe = Path(tmp) / "probe.c"
        calls = "".join(f"extern const struct wl_interface {n}_interface; "
                        f"dump(&{n}_interface);\n" for n in names)
        probe.write_text(PROBE + "int main(void) {\n" + calls + "}\n")
        exe = probe.with_suffix("")
        subprocess.run(["cc", probe, *sources, "-lwayland-client", "-o", exe], check=True)
        lines = subprocess.check_output([exe], text=True).splitlines()
    result = {}
    for line in lines:
        if line.startswith(" "):
            messages.append(line.strip())
        else:
            name, version = line.split()
            messages = []
            result[name] = int(version), messages
    if set(names) != result.keys():
        sys.exit("Interface names and exported symbols disagree")
    return result


def schema(interface, version):
    for kind in ("request", "event"):
        for opcode, message in enumerate(interface.findall(kind)):
            since = int(message.get("since", "1"))
            if since > version:
                continue
            signature = str(since) if since > 1 else ""
            types = []
            for arg in message.findall("arg"):
                if arg.get("allow-null") == "true":
                    signature += "?"
                code = {"int": "i", "uint": "u", "fixed": "f", "string": "s",
                        "object": "o", "new_id": "n", "array": "a", "fd": "h"}[arg.get("type")]
                if code == "n" and not arg.get("interface"):
                    signature += "su"
                signature += code
                if code in "on":
                    types.append(arg.get("interface", "-"))
            yield " ".join([kind[0].upper() + str(opcode), message.get("name"),
                            signature, *types]).strip()


def check_globals(actual, versions):
    pattern = r"wl_global_create\([^,]+,\s*&(\w+)_interface,\s*([^,]+),"
    for source in PROTOCOLS.glob("wayland*.c"):
        code = source.read_text()
        registrations = re.findall(pattern, code)
        if len(registrations) != code.count("wl_global_create("):
            sys.exit(f"Unrecognized global registration in {source.name}")
        for name, expression in registrations:
            value = expression.strip()
            # This dynamic version is covered by wayland_dmabuf_plan tests.
            if name == "zwp_linux_dmabuf_v1" and value == "version":
                continue
            if value == f"(int){name}_interface.version":
                continue
            if not value.isdecimal() or not 1 <= int(value) <= versions.get(name, 0):
                sys.exit(f"{source.name}: unsupported {name} version {value}")
    check_blood_globals(versions)


def _call_args(code, open_pos):
    """Split a call's top-level argument list; returns None when unclosed."""
    depth = 0
    args, cur = [], []
    i = open_pos
    while i < len(code):
        ch = code[i]
        if ch == '"':
            cur.append(ch); i += 1
            while i < len(code):
                if code[i] == '\\': cur.append(code[i:i+2]); i += 2; continue
                cur.append(code[i])
                if code[i] == '"': i += 1; break
                i += 1
            continue
        if ch == '(':
            depth += 1
            if depth > 1: cur.append(ch)
        elif ch == ')':
            depth -= 1
            if depth == 0:
                args.append(''.join(cur).strip())
                return args
            cur.append(ch)
        elif ch == ',' and depth == 1:
            args.append(''.join(cur).strip()); cur = []
        else:
            cur.append(ch)
        i += 1
    return None


def _blood_sources():
    files = []
    for path in HOST.rglob("*.blood"):
        if '.blood' in path.parts or path.name.endswith('_tests.blood'):
            continue
        if any(part in ('bench', 'fuzz', 'adversarial') for part in path.parts):
            continue
        files.append(path)
    return sorted(files)


def check_blood_globals(versions):
    sources = {p: re.sub(r'//[^\n]*', '', p.read_text()) for p in _blood_sources()}
    # @c_symbol("iface_interface") fn alias() definitions across the package.
    symbol_interfaces = {}
    for code in sources.values():
        for sym, fn in re.findall(
            r'@c_symbol\("(\w+?)_interface"\)\s*\n\s*fn\s+(\w+)\s*\(', code,
        ):
            symbol_interfaces.setdefault(fn, sym)
    consts = {}
    for code in sources.values():
        for name, value in re.findall(
            r'^\s*(?:(?:pub|priv)\s+)?const\s+(\w+)\s*:\s*(?:u32|i32)\s*=\s*(\d+)(?:u32|i32)?\s*$', code, re.M,
        ):
            consts[name] = int(value)
    checked = dynamic = 0
    for path, code in sources.items():
        local = {}
        for var, iface in re.findall(
            r'let\s+(\w+)\s*=\s*WlServerDirect\s*\.\s*(\w+?)_interface\s*\(\s*\)',
            code,
        ):
            local[var] = iface
        for var, service, method in re.findall(
            r'let\s+(\w+)\s*=\s*(\w+)\s*\.\s*(\w+)\s*\(\s*\)', code,
        ):
            if method in symbol_interfaces:
                local.setdefault(var, symbol_interfaces[method])
        for match in re.finditer(r'(?:WlServerDirect\s*\.\s*)?global_create\s*\(|desktop_ext_global_create\s*\(', code):
            if re.search(r'\bfn\s+$', code[:match.start()]):
                continue
            open_pos = match.end() - 1
            args = _call_args(code, open_pos)
            if args is None or len(args) < 3:
                sys.exit(f"{path.name}: unparsed global_create call")
            iface_expr, version_expr = args[1], args[2]
            iface_match = re.search(r'WlServerDirect\s*\.\s*(\w+?)_interface\s*\(\s*\)', iface_expr)
            if iface_match:
                iface = iface_match.group(1)
            elif re.fullmatch(r'\w+', iface_expr):
                if iface_expr in local:
                    iface = local[iface_expr]
                elif iface_expr in ('iface',):
                    # Forwarding wrapper (e.g. desktop_ext_global_create);
                    # callers of the wrapper are checked directly.
                    dynamic += 1
                    continue
                else:
                    sys.exit(f"{path.name}: unknown interface expression {iface_expr!r}")
            else:
                sym = re.search(r'\w+\s*\.\s*(\w+)\s*\(\s*\)', iface_expr)
                if sym and sym.group(1) in symbol_interfaces:
                    iface = symbol_interfaces[sym.group(1)]
                else:
                    sys.exit(f"{path.name}: unrecognized interface expression {iface_expr!r}")
            # Dynamic version helpers clamp to the advertised/compiled version.
            version_norm = re.sub(r'\.to_u?i32\(\)$', '', version_expr.strip())
            if version_norm in consts:
                version = consts[version_norm]
            elif re.fullmatch(r'\d+(?:u32|i32)?', version_norm):
                version = int(re.match(r'\d+', version_norm).group(0))
            elif any(token in version_norm for token in (
                'version', 'extension_protocol_version', 'ic_protocol_version',
            )):
                dynamic += 1
                if iface not in versions:
                    sys.exit(f"{path.name}: unknown global interface {iface}")
                continue
            else:
                sys.exit(f"{path.name}: unrecognized global version expression {version_expr!r}")
            limit = versions.get(iface, 0)
            if limit == 0:
                sys.exit(f"{path.name}: unknown global interface {iface}")
            if not 1 <= version <= limit:
                sys.exit(f"{path.name}: unsupported {iface} version {version} (max {limit})")
            checked += 1
    print(f"Checked {checked} Blood global versions ({dynamic} dynamic)")


def main():
    actual = compiled()
    roots = [PROTOCOLS, Path("/usr/share/wayland-protocols"), *map(Path, sys.argv[1:])]
    versions = {}
    for interface in ET.parse("/usr/share/wayland/wayland.xml").findall("interface"):
        versions[interface.get("name")] = int(interface.get("version"))
    expected = {}
    for root in roots:
        for path in sorted(root.rglob("*.xml")):
            for interface in ET.parse(path).findall("interface"):
                name = interface.get("name")
                versions[name] = max(versions.get(name, 0), int(interface.get("version")))
                if name in actual and int(interface.get("version")) >= actual[name][0]:
                    expected[name] = list(schema(interface, actual[name][0]))
    fallback = HERE / "wayland-wire.json"
    for name, (version, messages) in json.loads(fallback.read_text()).items():
        versions.setdefault(name, version)
        if name in actual and version == actual[name][0]:
            expected.setdefault(name, messages)
    check_globals(actual, versions)
    errors = 0
    for name, (version, messages) in actual.items():
        if name not in expected:
            print(f"Missing XML for {name} v{version}")
        elif messages != expected[name]:
            print(name, "expected", expected[name], "got", messages)
        else:
            continue
        errors += 1
    if errors:
        sys.exit(1)
    print(f"Verified {len(actual)} interfaces and {sum(map(len, expected.values()))} messages")


if __name__ == "__main__":
    main()
