#!/usr/bin/env python3
"""Generate C/Blood ABI helpers for legacy host structs and owned tables.

These are ABI bindings only (no policy): Blood-owned protocol hosts access
C-owned WmwlHost/WmwlSurface records through generated one-line get/set/addr/
offset shims until the owning state moves to Blood. The surface pending/cache
mirrors and TabletHostState allocation/free lists are generated from explicit
field specs validated against the Blood structs, so adding a field without a
matching mirror fails the `--check` run.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HOST = ROOT / "instantwm"
C_TARGET = HOST / "generated/wmwl_fields_generated.c"
B_TARGET = HOST / "generated/wayland_host_fields_generated.blood"
SURFACE_TARGET = HOST / "generated/surface_host_fields_generated.blood"
TABLET_TARGET = HOST / "generated/tablet_host_fields_generated.blood"
SURFACE_LIFECYCLE = HOST / "backend/wayland/surface/surface_lifecycle.blood"
TABLET_SOURCE = HOST / "backend/wayland/tablet/tablet_host.blood"
STRUCTS = [
    "WmwlHost", "WmwlSurface", "WmwlBuffer", "WmwlShmPool", "WmwlPtr", "WmwlKbd", "WmwlBar",
    "WmwlOutputRes", "WmwlParentOutput", "WmwlLockSurface", "WmwlSessionLock",
    "WmwlTouch", "WmwlSeatRes", "WmwlPositioner", "WmwlEvent",
    "WmwlInputSerial", "WmwlInputSerialHistory",
    "WmwlActivationToken", "WmwlSceneItem", "WmwlOutput", "WmwlScreen",
    "WmwlDataSource", "WmwlPendingKey", "WmwlFallbackFace",
    "WmwlRegionRect", "WmwlRegion", "WmwlSyncState",
    "WmwlProps", "WmwlEwmhClient", "Xwl", "XwlWindow", "XwlWindowPolicy",
    "XwlClipboardState", "XwlDisplayFdState", "XwlSizeHints",
    "XwlSurfaceAssocState",
]

# Surface pending/cache mirrors: (Blood field, WmwlSurface field, kind).
# Kinds: i32, flag, count (read clamped at 0), u32_ro (read-only host role).
SURFACE_PENDING_FIELDS = [
    ("role", "role", "u32_ro"),
    ("has_geometry", "has_geometry", "flag"),
    ("geo_x", "geo_x", "i32"),
    ("geo_y", "geo_y", "i32"),
    ("geo_w", "geo_w", "i32"),
    ("geo_h", "geo_h", "i32"),
    ("geo_pending_valid", "geo_pending_valid", "flag"),
    ("geo_pending_x", "geo_pending_x", "i32"),
    ("geo_pending_y", "geo_pending_y", "i32"),
    ("geo_pending_w", "geo_pending_w", "i32"),
    ("geo_pending_h", "geo_pending_h", "i32"),
    ("input_region_set", "input_region_set", "flag"),
    ("input_pending", "input_pending", "flag"),
    ("input_pending_set", "input_pending_set", "flag"),
    ("input_count", "input_count", "count"),
    ("input_pending_count", "input_pending_count", "count"),
    ("opaque_region_set", "opaque_region_set", "flag"),
    ("opaque_pending", "opaque_pending", "flag"),
    ("opaque_pending_set", "opaque_pending_set", "flag"),
    ("opaque_count", "opaque_count", "count"),
    ("opaque_pending_count", "opaque_pending_count", "count"),
    ("buffer_transform", "buffer_transform", "i32"),
    ("buffer_transform_pending_valid", "buffer_transform_pending_valid", "flag"),
    ("buffer_transform_pending", "buffer_transform_pending", "i32"),
    ("buffer_scale", "buffer_scale", "i32"),
    ("buffer_scale_pending_valid", "buffer_scale_pending_valid", "flag"),
    ("buffer_scale_pending", "buffer_scale_pending", "i32"),
    ("attach_offset_pending", "attach_offset_pending", "flag"),
    ("attach_offset_x", "attach_offset_x", "i32"),
    ("attach_offset_y", "attach_offset_y", "i32"),
]
SURFACE_CACHE_FIELDS = [
    ("sub_pending_attach_valid", "sub_pending_attach_valid", "flag"),
    ("sub_cached_valid", "sub_cached_valid", "flag"),
    ("sub_cached_buffer_set", "sub_cached_buffer_set", "flag"),
    ("sub_cached_geometry_valid", "sub_cached_geometry_valid", "flag"),
    ("sub_cached_geo_x", "sub_cached_geo_x", "i32"),
    ("sub_cached_geo_y", "sub_cached_geo_y", "i32"),
    ("sub_cached_geo_w", "sub_cached_geo_w", "i32"),
    ("sub_cached_geo_h", "sub_cached_geo_h", "i32"),
    ("sub_cached_input_valid", "sub_cached_input_valid", "flag"),
    ("sub_cached_input_set", "sub_cached_input_set", "flag"),
    ("sub_cached_input_count", "sub_cached_input_count", "count"),
    ("sub_cached_opaque_valid", "sub_cached_opaque_valid", "flag"),
    ("sub_cached_opaque_set", "sub_cached_opaque_set", "flag"),
    ("sub_cached_opaque_count", "sub_cached_opaque_count", "count"),
    ("sub_cached_transform_valid", "sub_cached_transform_valid", "flag"),
    ("sub_cached_transform", "sub_cached_transform", "i32"),
    ("sub_cached_scale_valid", "sub_cached_scale_valid", "flag"),
    ("sub_cached_scale", "sub_cached_scale", "i32"),
    ("sub_cached_offset_valid", "sub_cached_offset_valid", "flag"),
    ("sub_cached_offset_x", "sub_cached_offset_x", "i32"),
    ("sub_cached_offset_y", "sub_cached_offset_y", "i32"),
    ("fifo_wait_pending", "fifo_wait_pending", "flag"),
    ("sub_position_pending", "sub_position_pending", "flag"),
    ("sub_x", "sub_x", "i32"),
    ("sub_y", "sub_y", "i32"),
    ("sub_pending_x", "sub_pending_x", "i32"),
    ("sub_pending_y", "sub_pending_y", "i32"),
]

# TabletHostState owned allocations: (field, size expression). Every u64 field
# of TabletHostState must be either here or in TABLET_BORROWED.
TABLET_OWNED = [
    ("tablets", "std.mem.size_of<TabletHostDevice>() * TABLET_MAX_DEVICES.to_u64()"),
    ("tools", "std.mem.size_of<TabletHostTool>() * TABLET_MAX_TOOLS.to_u64()"),
    ("pads", "std.mem.size_of<TabletHostPad>() * TABLET_MAX_PADS.to_u64()"),
    ("heads", "8u64 * TABLET_HOST_HEAD_COUNT.to_u64()"),
    ("manager_impl", "std.mem.size_of<TabletHostManagerImpl>()"),
    ("seat_impl", "std.mem.size_of<TabletHostSeatImpl>()"),
    ("device_impl", "std.mem.size_of<TabletHostDeviceImpl>()"),
    ("tool_impl", "std.mem.size_of<TabletHostToolImpl>()"),
    ("pad_impl", "std.mem.size_of<TabletHostPadImpl>()"),
    ("pad_group_impl", "std.mem.size_of<TabletHostGroupImpl>()"),
    ("pad_ring_impl", "std.mem.size_of<TabletHostRingImpl>()"),
    ("pad_strip_impl", "std.mem.size_of<TabletHostStripImpl>()"),
    ("pad_dial_impl", "std.mem.size_of<TabletHostDialImpl>()"),
    ("parent_tablet_listener", "std.mem.size_of<TabletHostParentTabletListener>()"),
    ("parent_tool_listener", "std.mem.size_of<TabletHostParentToolListener>()"),
    ("parent_pad_listener", "std.mem.size_of<TabletHostParentPadListener>()"),
    ("parent_ring_listener", "std.mem.size_of<TabletHostParentRingListener>()"),
    ("parent_strip_listener", "std.mem.size_of<TabletHostParentStripListener>()"),
    ("parent_dial_listener", "std.mem.size_of<TabletHostParentDialListener>()"),
    ("parent_group_listener", "std.mem.size_of<TabletHostParentGroupListener>()"),
    ("parent_seat_listener", "std.mem.size_of<TabletHostParentSeatListener>()"),
]
TABLET_BORROWED = {"host", "seats_head", "parent_mgr", "parent_seat"}

CLANG = os.environ.get("BLOOD_CC") or shutil.which("clang-19") or shutil.which("clang")
if not CLANG:
    raise SystemExit("clang-19 or clang is required (or set BLOOD_CC)")
CLANG_ARGS = [
    CLANG, "-std=c11", "-Iinstantwm", "-I/usr/include/freetype2",
    "-I/usr/include/dbus-1.0", "-I/usr/lib/dbus-1.0/include",
    "-I/usr/lib/x86_64-linux-gnu/dbus-1.0/include", "-I/usr/include/libdrm",
    "-Xclang", "-ast-dump=json", "-Xclang", "-ast-dump-filter={name}",
    "-fsyntax-only", str(HOST / "wayland_host.h"),
]


def fields_of(name):
    out = subprocess.check_output(
        [a.format(name=name) for a in CLANG_ARGS],
        cwd=ROOT, stderr=subprocess.DEVNULL,
    ).decode()
    dec = json.JSONDecoder()
    idx = 0
    while idx < len(out):
        while idx < len(out) and out[idx].isspace():
            idx += 1
        if idx >= len(out):
            break
        obj, idx = dec.raw_decode(out, idx)
        if obj.get("kind") == "RecordDecl" and obj.get("name") == name and obj.get("completeDefinition"):
            names = []
            for child in obj.get("inner", []):
                if child.get("kind") != "FieldDecl":
                    continue
                field = child.get("name", "")
                if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", field):
                    names.append(field)
            if names:
                return names
    raise SystemExit(f"no fields found for {name}")


def blood_struct_fields(path, name):
    text = path.read_text()
    match = re.search(r"pub struct " + re.escape(name) + r" \{(.*?)\n\}", text, re.S)
    if not match:
        raise SystemExit(f"{path}: no struct {name}")
    fields = {}
    for field, typ in re.findall(r"pub\s+(\w+):\s*([^,\n]+),", match.group(1)):
        fields[field] = typ.strip()
    if not fields:
        raise SystemExit(f"{path}: struct {name} has no fields")
    return fields


def generate_surface_mirrors():
    host_fields = set(fields_of("WmwlSurface"))
    pending_fields = blood_struct_fields(SURFACE_LIFECYCLE, "SurfacePendingState")
    cache_fields = blood_struct_fields(SURFACE_LIFECYCLE, "SubsurfaceCacheState")
    pending_names = [name for name, _, _ in SURFACE_PENDING_FIELDS]
    cache_names = [name for name, _, _ in SURFACE_CACHE_FIELDS]
    if pending_names != list(pending_fields):
        raise SystemExit(
            "SurfacePendingState field mirror is stale: "
            f"spec={pending_names} struct={list(pending_fields)}"
        )
    expected_cache = ["pending"] + cache_names
    if expected_cache != list(cache_fields):
        raise SystemExit(
            "SubsurfaceCacheState field mirror is stale: "
            f"spec={expected_cache} struct={list(cache_fields)}"
        )
    for _, host_field, _ in SURFACE_PENDING_FIELDS + SURFACE_CACHE_FIELDS:
        if host_field not in host_fields:
            raise SystemExit(f"WmwlSurface has no field {host_field}")

    lines = [
        "namespace instantwm",
        "",
        "// Generated by scripts/generate_host_fields.py from wayland_host.h,",
        "// SurfacePendingState and SubsurfaceCacheState. Do not edit by hand.",
        "// Mirrors pending/cache fields between the Blood structs and WmwlSurface;",
        "// field lists are validated against the structs on every --check run.",
        "",
    ]

    def read_target(spec, prefix):
        return [f"{name}: {prefix}{name}," for name, _, _ in spec]

    lines += [
        "pub fn sf_pending_read(s: u64) -> SurfacePendingState needs { HostFieldAccessors } {",
    ]
    for name, host_field, kind in SURFACE_PENDING_FIELDS:
        if kind == "count":
            lines.append(
                f"    let {name}_raw = sf_u64_i32(hostfield_get_WmwlSurface_{host_field}(s))"
            )
    lines.append("    SurfacePendingState {")
    for name, host_field, kind in SURFACE_PENDING_FIELDS:
        if kind == "i32":
            expr = f"sf_u64_i32(hostfield_get_WmwlSurface_{host_field}(s))"
        elif kind == "flag":
            expr = f"sf_flag(hostfield_get_WmwlSurface_{host_field}(s))"
        elif kind == "count":
            expr = (
                f"if {name}_raw > 0i32 {{ {name}_raw.to_u32() }} else {{ 0u32 }}"
            )
        else:
            expr = f"hostfield_get_WmwlSurface_{host_field}(s).to_u32()"
        lines.append(f"        {name}: {expr},")
    lines += ["    }", "}", ""]

    lines += [
        "pub fn sf_pending_write(s: u64, st: SurfacePendingState) needs { HostFieldAccessors } {",
    ]
    for name, host_field, kind in SURFACE_PENDING_FIELDS:
        if kind == "u32_ro":
            continue
        if kind == "i32":
            value = f"host_i32_bits(st.{name})"
        elif kind == "flag":
            value = f"sf_bool_u64(st.{name} != 0u32)"
        else:
            value = f"st.{name}.to_u64()"
        lines.append(f"    hostfield_set_WmwlSurface_{host_field}(s, {value})")
    lines += ["}", ""]

    lines += [
        "pub fn sf_cache_read(s: u64) -> SubsurfaceCacheState needs { HostFieldAccessors } {",
    ]
    for name, host_field, kind in SURFACE_CACHE_FIELDS:
        if kind == "count":
            lines.append(
                f"    let {name}_raw = sf_u64_i32(hostfield_get_WmwlSurface_{host_field}(s))"
            )
    lines.append("    let pending = sf_pending_read(s)")
    lines.append("    SubsurfaceCacheState {")
    lines.append("        pending: pending,")
    for name, host_field, kind in SURFACE_CACHE_FIELDS:
        if kind == "i32":
            expr = f"sf_u64_i32(hostfield_get_WmwlSurface_{host_field}(s))"
        elif kind == "flag":
            expr = f"sf_flag(hostfield_get_WmwlSurface_{host_field}(s))"
        elif kind == "count":
            expr = (
                f"if {name}_raw > 0i32 {{ {name}_raw.to_u32() }} else {{ 0u32 }}"
            )
        else:
            expr = f"hostfield_get_WmwlSurface_{host_field}(s).to_u32()"
        lines.append(f"        {name}: {expr},")
    lines += ["    }", "}", ""]

    lines += [
        "pub fn sf_cache_write(s: u64, st: SubsurfaceCacheState) needs { HostFieldAccessors } {",
        "    sf_pending_write(s, st.pending)",
    ]
    for name, host_field, kind in SURFACE_CACHE_FIELDS:
        if kind == "i32":
            value = f"host_i32_bits(st.{name})"
        elif kind == "flag":
            value = f"sf_bool_u64(st.{name} != 0u32)"
        else:
            value = f"st.{name}.to_u64()"
        lines.append(f"    hostfield_set_WmwlSurface_{host_field}(s, {value})")
    lines += ["}", ""]
    return "\n".join(lines).rstrip() + "\n"


def generate_tablet_tables():
    fields = blood_struct_fields(TABLET_SOURCE, "TabletHostState")
    pointers = {name for name, typ in fields.items() if typ == "u64"}
    owned = {name for name, _ in TABLET_OWNED}
    covered = owned | TABLET_BORROWED
    if owned & TABLET_BORROWED:
        raise SystemExit(f"tablet owned/borrowed overlap: {sorted(owned & TABLET_BORROWED)}")
    if pointers != covered:
        raise SystemExit(
            "TabletHostState allocation spec is stale: "
            f"missing={sorted(pointers - covered)} extra={sorted(covered - pointers)}"
        )
    lines = [
        "namespace instantwm",
        "",
        "// Generated by scripts/generate_host_fields.py from TabletHostState in",
        "// backend/wayland/tablet/tablet_host.blood. Do not edit by hand.",
        "// Owns allocation and teardown lists for the fixed host tables, dispatch",
        "// impl records and parent listener records; every u64 state field must be",
        "// classified as owned or borrowed on each --check run.",
        "",
        "pub fn tablet_host_alloc_owned_tables() -> (TabletHostState, bool)",
        "    needs { WlHeap, std.Unsafe } {",
        "    let state = TabletHostState.empty()",
    ]
    for field, size in TABLET_OWNED:
        lines.append(f"    state.{field} = tablet_host_alloc_bytes({size})")
    ok = " &&\n        ".join(f"state.{field} != 0u64" for field, _ in TABLET_OWNED)
    lines += [
        f"    let ok = {ok}",
        "    (state, ok)",
        "}",
        "",
        "pub fn tablet_host_free_owned_tables(state: TabletHostState) needs { WlHeap } {",
    ]
    for field, _ in TABLET_OWNED:
        lines.append(f"    wl_free_raw(state.{field})")
    lines += ["}"]
    return "\n".join(lines).rstrip() + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    c_lines = [
        "/* Generated by scripts/generate_host_fields.py. Do not edit by hand. */",
        "#include \"wayland_host.h\"",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "#include <string.h>",
        "",
        "/* Optional test/profiling FFI counters; -DWM_FFI_COUNT enables them.",
        " * Kinds: 0 get, 1 set, 2 addr, 3 offset, 4 size. Production builds compile",
        " * every tally to a no-op and read/reset return zero without counters. */",
        "#ifdef WM_FFI_COUNT",
        "static uint64_t wm_ffi_field_counts[5];",
        "void wm_ffi_field_reset(void) {",
        "    for (unsigned i = 0; i < 5u; ++i) wm_ffi_field_counts[i] = 0u;",
        "}",
        "uint64_t wm_ffi_field_read(uint32_t kind) {",
        "    return kind < 5u ? wm_ffi_field_counts[kind] : 0u;",
        "}",
        "#define WM_FFI_FIELD_TALLY(kind) (wm_ffi_field_counts[(kind)] += 1u)",
        "#else",
        "void wm_ffi_field_reset(void) {}",
        "uint64_t wm_ffi_field_read(uint32_t kind) { (void)kind; return 0u; }",
        "#define WM_FFI_FIELD_TALLY(kind) ((void)0)",
        "#endif",
        "",
    ]
    b_lines = [
        "namespace instantwm",
        "",
        "// Generated by scripts/generate_host_fields.py from wayland_host.h.",
        "// ABI field accessors for legacy C-owned host structs; no policy lives here.",
        "priv extern service HostFieldAccessors {",
    ]
    wrappers = []
    for struct in STRUCTS:
        for field in fields_of(struct):
            stem = f"{struct}_{field}"
            fn_stem = f"{struct}_{field}"
            c_lines += [
                f"uint64_t wmwl_field_get_{stem}(const {struct} *p) {{",
                f"    WM_FFI_FIELD_TALLY(0u);",
                f"    uint64_t v = 0u;",
                f"    memcpy(&v, &p->{field}, sizeof p->{field} < 8u ? sizeof p->{field} : 8u);",
                f"    return v;",
                f"}}",
                f"void wmwl_field_set_{stem}({struct} *p, uint64_t v) {{",
                f"    WM_FFI_FIELD_TALLY(1u);",
                f"    memcpy(&p->{field}, &v, sizeof p->{field} < 8u ? sizeof p->{field} : 8u);",
                f"}}",
                f"uint64_t wmwl_field_addr_{stem}({struct} *p) {{",
                f"    WM_FFI_FIELD_TALLY(2u);",
                f"    return (uint64_t)(uintptr_t)&p->{field};",
                f"}}",
                f"uint64_t wmwl_field_offset_{stem}(void) {{",
                f"    WM_FFI_FIELD_TALLY(3u);",
                f"    return (uint64_t)offsetof({struct}, {field});",
                f"}}",
            ]
            b_lines += [
                f"    fn get_{fn_stem}(p: u64) -> u64 = \"wmwl_field_get_{stem}\"",
                f"    fn set_{fn_stem}(p: u64, v: u64) = \"wmwl_field_set_{stem}\"",
                f"    fn addr_{fn_stem}(p: u64) -> u64 = \"wmwl_field_addr_{stem}\"",
                f"    fn offset_{fn_stem}() -> u64 = \"wmwl_field_offset_{stem}\"",
            ]
            wrappers += [
                f"pub fn hostfield_get_{fn_stem}(p: u64) -> u64 needs {{ HostFieldAccessors }} {{ HostFieldAccessors.get_{fn_stem}(p) }}",
                f"pub fn hostfield_set_{fn_stem}(p: u64, v: u64) needs {{ HostFieldAccessors }} {{ HostFieldAccessors.set_{fn_stem}(p, v) }}",
                f"pub fn hostfield_addr_{fn_stem}(p: u64) -> u64 needs {{ HostFieldAccessors }} {{ HostFieldAccessors.addr_{fn_stem}(p) }}",
                f"pub fn hostfield_offset_{fn_stem}() -> u64 needs {{ HostFieldAccessors }} {{ HostFieldAccessors.offset_{fn_stem}() }}",
            ]
        c_lines += [
            f"uint64_t wmwl_field_size_{struct}(void) {{",
            f"    WM_FFI_FIELD_TALLY(4u);",
            f"    return (uint64_t)sizeof({struct});",
            "}",
        ]
        b_lines += [
            f"    fn size_{struct}() -> u64 = \"wmwl_field_size_{struct}\"",
        ]
        wrappers += [
            f"pub fn hostfield_size_{struct}() -> u64 needs {{ HostFieldAccessors }} {{ HostFieldAccessors.size_{struct}() }}",
        ]
    b_lines.append("}")
    b_lines.append("")
    b_text = "\n".join(b_lines + wrappers).rstrip() + "\n"
    c_text = "\n".join(c_lines).rstrip() + "\n"
    surface_text = generate_surface_mirrors()
    tablet_text = generate_tablet_tables()
    outputs = [
        (C_TARGET, c_text),
        (B_TARGET, b_text),
        (SURFACE_TARGET, surface_text),
        (TABLET_TARGET, tablet_text),
    ]
    if args.check:
        for path, expected in outputs:
            if not path.exists() or path.read_text() != expected:
                raise SystemExit(f"stale generated accessors in {path}")
        return
    for path, text in outputs:
        path.write_text(text)


if __name__ == "__main__":
    main()
