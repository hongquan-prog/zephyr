# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

import re
from dataclasses import replace

from devicetree import dtlib, edtlib
from zvisorlib import (
    IVSHMEM_FLAT_COMPAT,
    UINT32_MAX,
    VM_BOOT_CPU_PROP,
    VM_COMPAT,
    VM_MEMORY_PROP,
    VM_PASSTHROUGH_PROP,
    VM_VCPUS_PROP,
    VM_VIRTUAL_PROP,
    ZVISOR_COMPAT,
    HostSnapshot,
    Node,
    NodeRef,
    ResourceMap,
    VmInput,
    ZvisorError,
    ZvisorInput,
    edt_specifier_irq,
    extract_node,
    join_cells,
    normalize_dt_name,
    require_uint,
)


def _ref_list(node: Node, name: str) -> tuple[NodeRef, ...]:
    prop = node.prop(name)
    if prop is None:
        return ()
    if (
        prop.kind != "cells"
        or not isinstance(prop.value, tuple)
        or not all(isinstance(item, NodeRef) for item in prop.value)
    ):
        raise node.source.error(f"{name} requires phandle references")
    return prop.value


def _virt_paths_from_root(root: Node, vm_id: int) -> frozenset[str]:
    return frozenset(ref.path for ref in _ref_list(root, VM_VIRTUAL_PROP) if ref.vm_id == vm_id)


def _guest_node(node: Node, virt_paths: frozenset[str], *, is_root: bool = False) -> Node:
    compatibles = node.strings("compatible")
    if is_root:
        return replace(
            node,
            children=tuple(_guest_node(child, virt_paths) for child in node.children),
        )
    virtualized = False
    if compatibles:
        if any(value.startswith(ZVISOR_COMPAT) for value in compatibles):
            raise node.source.error("Guest hardware node cannot use a ZVisor compatible")
        virtualized = node.path in virt_paths
    return replace(
        node,
        children=tuple(_guest_node(child, virt_paths) for child in node.children),
        virtualized=virtualized,
    )


def _parse_pairs(
    root: Node,
    prop_name: str,
    vm_id: int,
    all_nodes: dict[str, Node],
    host_edt: edtlib.EDT,
    seen_guests: set[str],
) -> list[tuple[Node, NodeRef]]:
    refs = _ref_list(root, prop_name)
    if len(refs) % 2 != 0:
        raise root.source.error(f"{prop_name} entries must be pairs of <&guest &host>")
    pairs: list[tuple[Node, NodeRef]] = []
    for idx in range(0, len(refs), 2):
        guest_ref = refs[idx]
        host_ref = refs[idx + 1]
        if guest_ref.vm_id != vm_id or guest_ref.path not in all_nodes or guest_ref.path == "/":
            raise root.source.error(f"{prop_name} entry must reference a Guest node in this VM")
        if guest_ref.path in seen_guests:
            raise root.source.error(f"{guest_ref.path}: duplicate VM resource mapping")
        seen_guests.add(guest_ref.path)
        if host_ref.vm_id is not None:
            raise root.source.error(f"{prop_name} target must reference a Host node")
        if host_edt.get_node(host_ref.path) is None:
            raise root.source.error(f"Host target {host_ref.path} does not exist")
        pairs.append((all_nodes[guest_ref.path], host_ref))
    return pairs


def parse_resource_map(root: Node, vm_id: int, host_edt: edtlib.EDT) -> ResourceMap:
    all_nodes = {node.path: node for node in root.walk()}
    seen_guests: set[str] = set()

    vcpus: dict[str, NodeRef] = {}
    for guest_node, host_ref in _parse_pairs(
        root, VM_VCPUS_PROP, vm_id, all_nodes, host_edt, seen_guests
    ):
        is_guest_cpu = guest_node.path.startswith("/cpus/") and (
            guest_node.strings("device_type") == ("cpu",)
            or guest_node.path.rsplit("/", 1)[1].startswith("cpu@")
        )
        if not is_guest_cpu or not host_ref.path.startswith("/cpus/"):
            raise guest_node.source.error("CPU mapping must pair a Guest CPU with a Host CPU")
        vcpus[guest_node.path] = host_ref

    memory: dict[str, NodeRef] = {}
    for guest_node, host_ref in _parse_pairs(
        root, VM_MEMORY_PROP, vm_id, all_nodes, host_edt, seen_guests
    ):
        if not host_ref.path.startswith("/reserved-memory/"):
            raise guest_node.source.error("memory source must be Host reserved-memory")
        memory[guest_node.path] = host_ref

    host_devices: dict[str, NodeRef] = {}
    for guest_node, host_ref in _parse_pairs(
        root, VM_PASSTHROUGH_PROP, vm_id, all_nodes, host_edt, seen_guests
    ):
        if host_ref.path.startswith(("/cpus/", "/reserved-memory/")):
            raise guest_node.source.error("passthrough target must be a Host peripheral device")
        host_devices[guest_node.path] = host_ref

    virt_devices: set[str] = set()
    for ref in _ref_list(root, VM_VIRTUAL_PROP):
        if ref.vm_id != vm_id or ref.path not in all_nodes or ref.path == "/":
            raise root.source.error(
                f"{VM_VIRTUAL_PROP} entry must reference a Guest node in this VM"
            )
        if ref.path in virt_devices:
            raise root.source.error(f"{ref.path}: duplicate {VM_VIRTUAL_PROP} entry")
        if ref.path in host_devices:
            raise all_nodes[ref.path].source.error(
                "device cannot be both virtualized and passthrough"
            )
        if ref.path in memory and IVSHMEM_FLAT_COMPAT not in all_nodes[ref.path].strings(
            "compatible"
        ):
            raise all_nodes[ref.path].source.error(
                "memory backing and virtualization cannot describe the same node"
            )
        if ref.path in vcpus:
            raise all_nodes[ref.path].source.error(f"vCPU cannot be listed in {VM_VIRTUAL_PROP}")
        virt_devices.add(ref.path)

    boot_cpu: int | None = None
    if root.prop(VM_BOOT_CPU_PROP) is not None:
        boot_cpu = require_uint(root.number(VM_BOOT_CPU_PROP), root.path, UINT32_MAX)

    return ResourceMap(
        vcpus=vcpus,
        memory=memory,
        host_devices=host_devices,
        virt_devices=frozenset(virt_devices),
        boot_cpu=boot_cpu,
    )


def _dt_node_compats(node: dtlib.Node) -> tuple[str, ...]:
    prop = node.props.get("compatible")
    if prop is None or prop.type not in (dtlib.Type.STRING, dtlib.Type.STRINGS):
        return ()
    return tuple(prop.to_strings())


def _dt_node_enabled(node: dtlib.Node) -> bool:
    prop = node.props.get("status")
    if prop is None:
        return True
    try:
        return prop.to_string() in ("okay", "ok")
    except dtlib.DTError as error:
        raise ZvisorError(f"{node.path}: invalid status: {error}") from error


def _dt_single_cell(node: dtlib.Node, name: str) -> int:
    prop = node.props.get(name)
    if prop is None:
        raise ZvisorError(f"{node.path}: missing {name}")
    if prop.type != dtlib.Type.NUM:
        raise ZvisorError(f"{node.path}: invalid {name}")
    try:
        value = prop.to_num()
    except dtlib.DTError as error:
        raise ZvisorError(f"{node.path}: invalid {name}") from error
    return require_uint(value, node.path, UINT32_MAX)


def find_zvisor_containers(root: dtlib.Node) -> tuple[dtlib.Node, ...]:
    found: list[dtlib.Node] = []

    def walk(node: dtlib.Node) -> None:
        if ZVISOR_COMPAT in _dt_node_compats(node):
            if node.path == "/":
                raise ZvisorError(f"root node cannot use {ZVISOR_COMPAT}")
            found.append(node)
            return
        for child in node.nodes.values():
            walk(child)

    walk(root)
    return tuple(found)


def _normalize_dt_path(path: str) -> str:
    return re.sub(r"/+", "/", path).rstrip("/") or "/"


def path_in_subtrees(path: str, roots: tuple[str, ...]) -> bool:
    normalized = _normalize_dt_path(path)
    for root in roots:
        prefix = _normalize_dt_path(root)
        if prefix == "/" or normalized == prefix or normalized.startswith(prefix + "/"):
            return True
    return False


def _expand_host_path(dt: dtlib.DT, candidate: str) -> str:
    try:
        return dt.get_node(candidate).path
    except dtlib.DTError:
        pass
    if candidate.startswith("/"):
        return candidate
    alias, sep, rest = candidate.partition("/")
    target = dt.alias2node.get(alias)
    if target is None:
        return ""
    return (target.path.rstrip("/") + "/" + rest) if sep else target.path


def validate_no_host_references_to_containers(
    dt: dtlib.DT, container_paths: tuple[str, ...]
) -> None:
    for node in dt.node_iter():
        if path_in_subtrees(node.path, container_paths):
            continue
        for prop in node.props.values():
            if any(
                path_in_subtrees(target.path, container_paths)
                for target in prop.reference_targets.values()
            ):
                raise ZvisorError(f"{node.path}: Host property references a Guest resource")
            if node.path == "/chosen" and prop.type in (dtlib.Type.STRING, dtlib.Type.STRINGS):
                for value in prop.to_strings():
                    candidates = (value, value.split(":", 1)[0]) if ":" in value else (value,)
                    for candidate in candidates:
                        resolved = _expand_host_path(dt, candidate) if candidate else ""
                        if resolved and path_in_subtrees(resolved, container_paths):
                            raise ZvisorError(
                                f"{node.path}: Host property references a Guest resource"
                            )
    for alias, target in dt.alias2node.items():
        if path_in_subtrees(target.path, container_paths):
            raise ZvisorError(f"/aliases: alias '{alias}' references a Guest resource")


def _resolve_relative_dt_node(root_node: dtlib.Node, path: str) -> dtlib.Node | None:
    if not path.startswith("/"):
        return None
    prefix = root_node.path.rstrip("/")
    try:
        target = root_node.dt.get_node(prefix + path)
    except dtlib.DTError:
        return None
    requested = [part for part in path.split("/") if part]
    actual = [part for part in target.path[len(prefix) :].split("/") if part]
    if any(
        "@" in part and normalize_dt_name(part) != name
        for part, name in zip(requested, actual, strict=True)
    ):
        return None
    return target


def _resolve_guest_string_target(vm_dt_node: dtlib.Node, value: str) -> dtlib.Node | None:
    if not value:
        return None
    if value.startswith("/"):
        return _resolve_relative_dt_node(vm_dt_node, value)
    aliases = vm_dt_node.nodes.get("aliases")
    if aliases is None:
        return None
    alias_name, _, rest = value.partition("/")
    alias_prop = aliases.props.get(alias_name)
    if alias_prop is None:
        return None
    if alias_prop.type is dtlib.Type.PATH:
        base = alias_prop.to_path()
        if not path_in_subtrees(base.path, (vm_dt_node.path,)):
            return None
    elif alias_prop.type is dtlib.Type.STRING:
        base = _resolve_relative_dt_node(vm_dt_node, alias_prop.to_string())
    else:
        return None
    if base is None:
        return None
    return _resolve_relative_dt_node(base, "/" + rest) if rest else base


def _validate_guest_string_paths(
    root: Node, vm_dt_node: dtlib.Node, dt: dtlib.DT, container_paths: tuple[str, ...]
) -> None:
    for node in root.walk():
        if node.path not in ("/aliases", "/chosen", "/config"):
            continue
        for prop in node.properties:
            if prop.kind != "strings":
                continue
            for value in prop.strings():
                if not value:
                    continue
                if node.path == "/aliases":
                    if _resolve_relative_dt_node(vm_dt_node, value) is not None:
                        continue
                    try:
                        resolved = dt.get_node(value).path
                    except dtlib.DTError:
                        resolved = value if value.startswith("/") else ""
                    if resolved and path_in_subtrees(resolved, container_paths):
                        raise node.source.error(
                            f"{prop.name}: cross-VM or container path reference is not allowed"
                        )
                    raise node.source.error(
                        f"{prop.name}: Guest alias path {value!r} does not exist in this VM"
                    )
                candidates = (value, value.split(":", 1)[0]) if ":" in value else (value,)
                if any(_resolve_guest_string_target(vm_dt_node, c) is not None for c in candidates):
                    continue
                for candidate in candidates:
                    if not candidate:
                        continue
                    try:
                        resolved = dt.get_node(candidate).path
                    except dtlib.DTError:
                        resolved = candidate if candidate.startswith("/") else ""
                    if resolved and path_in_subtrees(resolved, container_paths):
                        raise node.source.error(
                            f"{prop.name}: cross-VM or container path reference is not allowed"
                        )


def extract_from_dt(dt: dtlib.DT, containers: tuple[dtlib.Node, ...]) -> ZvisorInput:
    container_paths = tuple(node.path for node in containers)
    enabled_containers = [node for node in containers if _dt_node_enabled(node)]
    if len(enabled_containers) > 1:
        raise ZvisorError(f"exactly one enabled {ZVISOR_COMPAT} node is required")
    if not enabled_containers:
        return ZvisorInput(())

    collection = enabled_containers[0]

    boundaries: dict[str, int] = {}
    for child in collection.nodes.values():
        if not _dt_node_enabled(child):
            continue
        if VM_COMPAT not in _dt_node_compats(child):
            raise ZvisorError(f"{child.path}: expected {VM_COMPAT}")
        vm_id = _dt_single_cell(child, "reg")
        if vm_id in boundaries.values():
            raise ZvisorError(f"{child.path}: duplicate VM identifier {vm_id}")
        boundaries[child.path] = vm_id

    vms = []
    for path, vm_id in sorted(boundaries.items(), key=lambda item: item[1]):
        vm_dt_node = dt.get_node(path)
        raw_root = extract_node(vm_dt_node, boundaries)
        virt_paths = _virt_paths_from_root(raw_root, vm_id)
        root = _guest_node(raw_root, virt_paths, is_root=True)
        for node in root.walk():
            for prop in node.properties:
                allow_host = node.path == "/" and prop.name in (
                    VM_VCPUS_PROP,
                    VM_MEMORY_PROP,
                    VM_PASSTHROUGH_PROP,
                )
                for ref in prop.references:
                    if ref.vm_id not in (None, vm_id) or (
                        ref.vm_id is None and path_in_subtrees(ref.path, container_paths)
                    ):
                        raise node.source.error(f"{prop.name}: cross-VM reference is not allowed")
                    if ref.vm_id is None and not allow_host:
                        raise node.source.error(
                            f"{prop.name}: Guest property cannot reference Host node {ref.path}"
                        )
        _validate_guest_string_paths(root, vm_dt_node, dt, container_paths)
        vms.append(VmInput(vm_id, root))
    return ZvisorInput(tuple(vms))


def _host_node_raw_regs(host_node: edtlib.Node) -> list[tuple[int, int]]:
    regs = host_node.regs
    if host_node.parent is None or not regs or regs[0].addr is None or regs[0].size is None:
        return []
    if host_node.parent.path == "/":
        return [(reg.addr, reg.size) for reg in regs]
    data = host_node._node.props["reg"].value
    width = len(data) // len(regs)
    parent_addr_cells = host_node.parent._node.props.get("#address-cells")
    addr_bytes = 4 * (parent_addr_cells.to_num() if parent_addr_cells is not None else 2)
    return [
        (dtlib.to_num(data[offset : offset + addr_bytes]), reg.size)
        for offset, reg in zip(range(0, len(data), width), regs, strict=True)
    ]


def _translate_host_reg_segments(
    addr: int, size: int, parent: edtlib.Node | None
) -> list[tuple[int, int, int]]:
    """Translate [addr, addr + size) into reachable (reg_offset, cpu_addr, size) pieces."""
    if size <= 0:
        return []
    segments = [(0, addr, size)]
    while parent is not None and parent.path != "/" and segments:
        if "ranges" not in parent._node.props:
            return []
        if parent.ranges:
            next_segments: list[tuple[int, int, int]] = []
            for reg_off, bus_addr, seg_size in segments:
                seg_end = bus_addr + seg_size
                for entry in parent.ranges:
                    if (
                        entry.child_bus_addr is None
                        or entry.parent_bus_addr is None
                        or entry.length is None
                        or entry.length <= 0
                    ):
                        continue
                    ov_start = max(bus_addr, entry.child_bus_addr)
                    ov_end = min(seg_end, entry.child_bus_addr + entry.length)
                    if ov_start < ov_end:
                        next_segments.append(
                            (
                                reg_off + (ov_start - bus_addr),
                                entry.parent_bus_addr + (ov_start - entry.child_bus_addr),
                                ov_end - ov_start,
                            )
                        )
            segments = next_segments
        parent = parent.parent
    return segments


def host_active_cpu_regs(host_node: edtlib.Node) -> list[tuple[int, int]]:
    return [
        (cpu_addr, seg_size)
        for raw_addr, raw_size in _host_node_raw_regs(host_node)
        for _, cpu_addr, seg_size in _translate_host_reg_segments(
            raw_addr, raw_size, host_node.parent
        )
    ]


def host_contiguous_cpu_regs(host_node: edtlib.Node) -> list[tuple[int, int]] | None:
    raw_regs = _host_node_raw_regs(host_node)
    if len(raw_regs) != len(host_node.regs):
        return None
    result: list[tuple[int, int]] = []
    for raw_addr, raw_size in raw_regs:
        segments = _translate_host_reg_segments(raw_addr, raw_size, host_node.parent)
        if not segments:
            return None
        segments.sort(key=lambda item: item[0])
        if segments[0][0] != 0:
            return None
        base_cpu = segments[0][1]
        cursor = 0
        for reg_off, cpu_addr, seg_size in segments:
            if reg_off > cursor or cpu_addr != base_cpu + reg_off:
                return None
            cursor = max(cursor, reg_off + seg_size)
        if cursor != raw_size:
            return None
        result.append((base_cpu, raw_size))
    return result


def _host_node_is_memory(host_node: edtlib.Node) -> bool:
    raw_type = host_node._node.props.get("device_type")
    if raw_type is not None and "memory" in raw_type.to_strings():
        return True
    return "mmio-sram" in host_node.compats


def build_host_snapshot(host_edt: edtlib.EDT) -> HostSnapshot:
    sram = host_edt.chosen_node("zephyr,sram")
    ram_start, ram_size = 0, 0
    if sram is not None:
        sram_regs = host_contiguous_cpu_regs(sram)
        if not sram_regs:
            raise ZvisorError(f"{sram.path}: chosen Host SRAM requires a contiguous physical range")
        ram_start, ram_size = sram_regs[0]
    irq_users: dict[tuple[str, int], list[str]] = {}
    active_regs: list[tuple[int, int, str]] = []
    vtimer_irq: int | None = None
    for host_node in host_edt.nodes:
        if host_node.status not in ("okay", "ok"):
            continue
        for specifier in host_node.interrupts:
            mapped = edt_specifier_irq(specifier)
            if mapped is not None:
                irq_users.setdefault((mapped[0], mapped[1]), []).append(host_node.path)
        if "arm,armv8-timer" in host_node.compats and len(host_node.interrupts) >= 3:
            mapped_vtimer = edt_specifier_irq(host_node.interrupts[2])
            if mapped_vtimer is not None:
                vtimer_irq = mapped_vtimer[1]
        if (
            host_node.path in ("/", "/cpus", "/reserved-memory")
            or host_node.path.startswith(("/cpus/", "/reserved-memory/"))
            or _host_node_is_memory(host_node)
        ):
            continue
        for cpu_addr, seg_size in host_active_cpu_regs(host_node):
            active_regs.append((cpu_addr, seg_size, host_node.path))
    return HostSnapshot(
        ram_start=ram_start,
        ram_size=ram_size,
        irq_users={key: tuple(paths) for key, paths in irq_users.items()},
        active_regs=tuple(active_regs),
        vtimer_irq=vtimer_irq,
    )


def guest_timebase(cpu: Node, cpus: Node) -> int:
    prop = cpu.prop("timebase-frequency") or cpus.prop("timebase-frequency")
    if prop is None:
        raise cpu.source.error("missing timebase-frequency")
    return join_cells(prop.numbers())


def edt_timebase(cpu: edtlib.Node) -> int | None:
    for node in (cpu, cpu.parent):
        prop = node._node.props.get("timebase-frequency")
        if prop is not None:
            return join_cells(tuple(prop.to_nums()))
    return None
