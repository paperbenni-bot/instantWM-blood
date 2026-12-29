#!/usr/bin/env python3
"""Check production Backend providers, shared Wayland paths and host calls.

See docs/BACKEND-CONFORMANCE.md for the matrix and behavioral tests.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SERVICE = ROOT / "instantwm/runtime/backend.blood"
MATRIX = ROOT / "docs/BACKEND-CONFORMANCE.md"

STACKS = {"X11": "x11", "Nested": "wayland-nested", "DRM": "wayland-drm"}
MOVED_HOSTS = {
    "x11": "instantwm/backend/x11/x11.blood",
    "wayland": "instantwm/backend/wayland/core/wayland.blood",
}
# Common Wayland methods must be identical after removing comments and
# whitespace. These are the only transport-dependent implementations.
TRANSPORT = {"fd", "next_event", "flush", "screen_rect", "outputs",
             "apply_input_config", "apply_monitor_config"}

METHOD_RE = re.compile(r"^\s*fn ([a-z_][a-z0-9_]*)\(")
LAYER_RE = re.compile(r"^pub layer (\w+)\([^)]*\): Backend\b.*\{", re.M)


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


def block(source: str, opening: int) -> str:
    depth = 1
    for token in re.finditer(r'"(?:\\.|[^"\\])*"|[{}]', source[opening + 1:]):
        if token[0] == "{":
            depth += 1
        elif token[0] == "}":
            depth -= 1
            if depth == 0:
                return source[opening + 1:opening + 1 + token.start()]
    raise ValueError("unclosed source block")


def parse_stacks() -> dict[str, dict[str, str]]:
    """Read the actual provider lists surrounding each run_session call."""
    session = "\n".join(map(strip_comment, (ROOT / "instantwm/session.blood").read_text().splitlines()))
    layers = {}
    for path in (ROOT / "instantwm").rglob("*.blood"):
        if '.blood' in path.parts or not path.is_file() or path.name.endswith("_tests.blood"):
            continue
        source = "\n".join(map(strip_comment, path.read_text().splitlines()))
        for layer in LAYER_RE.finditer(source):
            if layer[1] in layers:
                raise SystemExit(f"duplicate backend layer {layer[1]}")
            body = block(source, layer.end() - 1)
            methods = {}
            for method in re.finditer(METHOD_RE.pattern, body, re.M):
                code = block(body, body.index("{", method.end()))
                methods[method[1]] = re.sub(r"\s+", "", code)
            layers[layer[1]] = methods
    result = {}
    for match in re.finditer(r"provide\s*\{([^{}]*)\}\s*\{", session):
        body = block(session, match.end() - 1)
        for stack, name in STACKS.items():
            if not re.search(r"run_session\([^)]*\"" + re.escape(name) + r"\"", body):
                continue
            methods = {}
            for provider in re.findall(r"(\w+)\s*\(", match[1]):
                methods.update(layers.get(provider, {}))
            result[stack] = methods
    for stack, name in STACKS.items():
        if stack not in result:
            raise SystemExit(f"cannot find live providers for {stack} ({name})")
    return result

# Necessary call edges at the host boundary. Native tests exercise outcomes.
# Callers are looked up across production backend modules so mechanical host
# splits do not invalidate the matrix.
HOST_CALLS = {
    "core_open_nested_impl": ["host_connect", "dmabuf_register_for_card"],
    "core_wmwl_poll_event_impl": ["core_host_pump_events_impl"],
    "core_host_pump_events_impl": ["event_loop_dispatch", "layer_focus_reconcile"],
    "core_wmwl_flush": ["core_host_flush_impl"],
    "core_host_flush_impl": ["sync_pump", "frame_presented", "display_flush_clients"],
    "drm_open_impl": ["wmwl_open_headless_deferred", "drm_find_and_open_card", "dmabuf_register_for_card"],
    "drm_find_and_open_card": ["drm_prepare_card", "drm_secondary_heads", "drm_discard_card"],
    "drm_submit_head": ["drm_fb_for_bo", "drm_submit_copy"],
    "drm_handle_input": ["drm_keyboard_event", "drm_queue_pad_binding"],
    "drm_keyboard_event": ["host_key_at"],
    "drm_seat_disable_impl": ["drm_release_keys", "libseat_disable_seat"],
    "drm_reprobe_impl": ["drm_discover", "drm_prepare_outputs", "drm_retire_outputs", "drm_close_unshared"],
    "drm_prepare_outputs": ["drm_borrow_scanout", "drm_allocate_scanout"],
    "drm_input_config_impl": ["libinput_device_config_tap_set_drag_enabled"],
    "dmabuf_register_for_card_host": ["dmabuf_probe_impl", "dmabuf_open_renderer", "wayland_dmabuf_plan", "dmabuf_publish_globals"],
    "lease_device_send_hardware_connectors": ["discovery_fd", "lease_send_word", "connector_count"],
    "input_key_result_impl": ["shortcut_repeat_plan", "event_source_timer_update"],
    "rl_frame_presented_export": ["surface_send_frame_done", "sync_surface_presented",
                                  "surface_ext_presented", "presentation_present",
                                  "rl_buffer_send_release_impl"],
    "x11w_select_input": ["select_randr_input"],
}

def function_body(source: str, caller: str) -> str:
    match = re.search(r"^\s*(?:(?:pub|priv)\s+)?fn\s+" + re.escape(caller) + r"\s*\(", source, re.M)
    if not match:
        return ""
    # Find the matching close parenthesis for the parameter list.
    pos = match.end() - 1
    depth = 0
    while pos < len(source):
        if source[pos] == "(":
            depth += 1
        elif source[pos] == ")":
            depth -= 1
            if depth == 0:
                pos += 1
                break
        pos += 1
    # Skip return type / Blood `needs { ... }` before the body brace.
    while pos < len(source) and source[pos] != "{":
        if source.startswith("needs", pos) and re.search(r"\bneeds\s*\{", source[pos:]):
            brace = source.index("{", pos)
            depth = 0
            while brace < len(source):
                if source[brace] == "{":
                    depth += 1
                elif source[brace] == "}":
                    depth -= 1
                    if depth == 0:
                        brace += 1
                        break
                brace += 1
            pos = brace
            continue
        pos += 1
    if pos >= len(source):
        return ""
    return block(source, pos)


def host_errors(sources: dict[str, str]) -> list[str]:
    cleaned = {
        name: re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"', '', source, flags=re.S)
        for name, source in sources.items()
    }
    errors = []
    for caller, callees in HOST_CALLS.items():
        matches = [
            (name, function_body(source, caller))
            for name, source in cleaned.items()
        ]
        bodies = [(name, body) for name, body in matches if body]
        if len(bodies) != 1:
            errors.append(f"{caller}: expected one production definition, found {[n for n, _ in bodies]}")
            continue
        filename, body = bodies[0]
        positions = []
        for callee in callees:
            call = re.search(r"\b" + callee + r"\s*\(", body)
            if call:
                positions.append(call.start())
            else:
                errors.append(f"{filename}: {caller} missing {callee}")
        if caller in {"drm_open_impl", "dmabuf_register_for_card_host"}:
            if positions != sorted(positions):
                errors.append(f"{filename}: {caller} graphics startup order must be {callees}")
    return errors

def event_errors() -> list[str]:
    """Fail closed when the two wire enums grow beyond the parity model."""
    errors = []
    specific = {
        "x11": ("EV_", {"CONFIGURE_NOTIFY", "REPARENT_NOTIFY", "CREATE_NOTIFY",
                         "SELECTION_CLEAR", "SELECTION_REQUEST", "ERROR", "MAP_NOTIFY"}),
        "wayland": ("WLEV_", {"TOUCH_BEGIN", "TOUCH_END", "TABLET_PAD_PRESS", "HOST_CLOSED", "OUTPUTS_APPLIED", "COMMITTED_SIZE"}),
    }
    shared = {}
    for host, (prefix, exceptions) in specific.items():
        header = (ROOT / f"instantwm/{host}_host.h").read_text()
        blood = (ROOT / MOVED_HOSTS[host]).read_text()
        wire = dict(re.findall(r"^\s*WM_EVENT_(\w+)\s*=\s*(\d+)", header, re.M))
        constants = dict(re.findall(r"^(?:(?:pub|priv)\s+)?const " + prefix + r"(\w+): u32 = (\d+)", blood, re.M))
        if wire != constants:
            errors.append(f"{host}: C and Blood event identifiers disagree")
        if not exceptions <= wire.keys():
            errors.append(f"{host}: stale host-specific event classification")
        shared[host] = {name.removeprefix("XI_"): int(value) for name, value in wire.items()
                        if name not in exceptions}
    if shared["x11"] != shared["wayland"] or sorted(shared["x11"].values()) != list(range(21)):
        errors.append("update backend/common/event_parity_tests.blood or classify a host-specific event")
    return errors


def parse_matrix() -> dict[str, dict[str, tuple[str, str]]]:
    rows: dict[str, dict[str, tuple[str, str]]] = {}
    for line in MATRIX.read_text().splitlines():
        if not line.startswith("|"):
            continue
        parts = [p.strip() for p in line.strip().strip("|").split("|")]
        if len(parts) != 4 or not re.fullmatch(r"[a-z_][a-z0-9_]*", parts[0]):
            continue
        method = parts[0]
        if method in rows:
            raise SystemExit(f"duplicate matrix row: {method}")
        rows[method] = {}
        for stack, cell in zip(STACKS, parts[1:]):
            mm = re.fullmatch(r"(impl|noop|inert)(?:\s*:\s*(.+))?", cell)
            if not mm:
                raise SystemExit(f"bad matrix cell for {method}/{stack}: {cell!r}")
            status, reason = mm.group(1), mm.group(2) or ""
            if status != "impl" and not reason:
                raise SystemExit(f"missing exception reason for {method}/{stack}")
            rows[method][stack] = (status, reason)
    return rows


def main() -> int:
    required, defaulted = parse_service()
    by_stack = parse_stacks()
    rows = parse_matrix()
    errors = event_errors()
    for method in sorted(set(rows) - (required | defaulted)):
        errors.append(f"stale matrix row: {method}")
    for method in sorted(required | defaulted):
        if method not in rows:
            errors.append(f"method missing from matrix: {method}")
            continue
        for stack, methods in by_stack.items():
            body = methods.get(method)
            status = rows[method][stack][0]
            if body is None:
                actual = "missing" if method in required else "noop"
            elif re.fullmatch(r"(?:let_=(?:\w+(?:\.len\(\))?|\(\w+,\w+\)))*", body):
                actual = "inert"
            else:
                actual = "impl"
            if actual != status:
                errors.append(f"{method}/{stack}: expected {status}, found {actual}")
        if method not in TRANSPORT and by_stack["Nested"].get(method) != by_stack["DRM"].get(method):
            errors.append(f"{method}: shared Wayland implementations diverge")
    for stack, prefix in [("Nested", ""), ("DRM", "drm_")]:
        for method, call in [("next_event", prefix + "poll_event"), ("flush", prefix + "flush"),
                             ("apply_input_config", "wayland_apply_input_config"),
                             ("paint_bar", "wayland_paint_bar"), ("next_event", "wmwl_event_to_backend")]:
            if not re.search(r"(?<![a-zA-Z0-9_])" + call + r"\(", by_stack[stack].get(method, "")):
                errors.append(f"{method}/{stack} missing {call}")
    sources = {
        path.relative_to(ROOT / "instantwm").as_posix(): path.read_text()
        for path in (ROOT / "instantwm/backend").rglob("*.blood")
        if not path.name.endswith(("_tests.blood", "_test_hooks.blood"))
    }
    errors.extend(host_errors(sources))
    if errors:
        for err in errors:
            print(f"FAIL {err}", file=sys.stderr)
        return 1
    print(f"ok backend conformance: {len(required | defaulted)} methods x {len(STACKS)} stacks")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
