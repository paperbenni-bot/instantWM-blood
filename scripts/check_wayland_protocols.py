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
    sources = sorted(HOST.glob("*-protocol.c")) + [HOST / "wayland_protocols.c"]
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


def check_globals(actual):
    versions = {name: version for name, (version, _) in actual.items()}
    for interface in ET.parse("/usr/share/wayland/wayland.xml").findall("interface"):
        versions[interface.get("name")] = int(interface.get("version"))
    pattern = r"wl_global_create\([^,]+,\s*&(\w+)_interface,\s*([^,]+),"
    for source in HOST.glob("wayland*.c"):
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


def main():
    actual = compiled()
    check_globals(actual)
    expected = {}
    for root in [HOST, Path("/usr/share/wayland-protocols"), *map(Path, sys.argv[1:])]:
        for path in sorted(root.rglob("*.xml")):
            for interface in ET.parse(path).findall("interface"):
                name = interface.get("name")
                if name in actual and int(interface.get("version")) >= actual[name][0]:
                    expected[name] = list(schema(interface, actual[name][0]))
    fallback = HERE / "wayland-wire.json"
    for name, (version, messages) in json.loads(fallback.read_text()).items():
        if name in actual and version == actual[name][0]:
            expected.setdefault(name, messages)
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
