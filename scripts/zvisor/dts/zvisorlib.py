# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

import dataclasses
import functools
import json
import os
import secrets
import types
import typing
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Any

from devicetree import dtlib

RESOURCE_SCHEMA_VERSION = 10
UINT64_MAX = (1 << 64) - 1
UINT32_MAX = (1 << 32) - 1
UINT16_MAX = (1 << 16) - 1

DEFAULT_BINDINGS_DIR = Path(__file__).resolve().parents[3] / "dts" / "bindings"

ZVISOR_COMPAT = "zephyr,zvisor"
VM_COMPAT = "zephyr,zvisor-vm"
IVSHMEM_FLAT_COMPAT = "qemu,ivshmem-flat"
VM_VCPUS_PROP = "zephyr,zvisor-vcpus"
VM_BOOT_CPU_PROP = "zephyr,zvisor-boot-cpu"
VM_MEMORY_PROP = "zephyr,zvisor-memory"
VM_PASSTHROUGH_PROP = "zephyr,zvisor-passthrough"
VM_VIRTUAL_PROP = "zephyr,zvisor-virtual"
VM_MAP_PROPS = frozenset(
    {
        VM_VCPUS_PROP,
        VM_BOOT_CPU_PROP,
        VM_MEMORY_PROP,
        VM_PASSTHROUGH_PROP,
        VM_VIRTUAL_PROP,
    }
)


class ZvisorError(Exception):
    """Invalid VM declaration, resource assignment or serialized configuration."""


@dataclass(frozen=True)
class SourceLocation:
    filename: str
    line: int
    path: str

    def error(self, message: str) -> ZvisorError:
        return ZvisorError(f"{self.filename}:{self.line}: {self.path}: {message}")


@dataclass(frozen=True)
class NodeRef:
    vm_id: int | None
    path: str


@dataclass(frozen=True)
class Property:
    name: str
    kind: str
    value: bool | str | tuple[int | str | NodeRef, ...]

    def numbers(self) -> tuple[int, ...]:
        if (
            self.kind != "cells"
            or not isinstance(self.value, tuple)
            or any(not isinstance(cell, int) or isinstance(cell, bool) for cell in self.value)
        ):
            raise ZvisorError(f"{self.name}: expected numeric cells")
        return self.value

    def strings(self) -> tuple[str, ...]:
        if (
            self.kind != "strings"
            or not isinstance(self.value, tuple)
            or any(not isinstance(value, str) for value in self.value)
        ):
            raise ZvisorError(f"{self.name}: expected strings")
        return self.value

    @property
    def references(self) -> tuple[NodeRef, ...]:
        return (
            tuple(value for value in self.value if isinstance(value, NodeRef))
            if isinstance(self.value, tuple)
            else ()
        )


@dataclass(frozen=True)
class Node:
    path: str
    properties: tuple[Property, ...]
    children: tuple[Node, ...]
    source: SourceLocation
    virtualized: bool = False

    def prop(self, name: str) -> Property | None:
        return next((prop for prop in self.properties if prop.name == name), None)

    def strings(self, name: str, default: tuple[str, ...] = ()) -> tuple[str, ...]:
        prop = self.prop(name)
        return default if prop is None else prop.strings()

    def boolean(self, name: str) -> bool:
        prop = self.prop(name)
        if prop is not None and prop.kind != "flag":
            raise self.source.error(f"{name} requires a boolean property")
        return prop is not None

    def number(self, name: str, default: int | None = None) -> int:
        prop = self.prop(name)
        if prop is None and default is not None:
            return default
        if prop is None:
            raise self.source.error(f"missing {name}")
        values = prop.numbers()
        if len(values) != 1:
            raise self.source.error(f"{name} requires one cell")
        return values[0]

    @property
    def enabled(self) -> bool:
        return self.strings("status", ("okay",)) in (("okay",), ("ok",))

    def walk(self):
        yield self
        for child in self.children:
            yield from child.walk()


@dataclass(frozen=True)
class VmInput:
    id: int
    root: Node


@dataclass(frozen=True)
class ZvisorInput:
    vms: tuple[VmInput, ...]


@dataclass(frozen=True)
class VCPU:
    id: int
    pcpu: int
    boot: bool


@dataclass(frozen=True)
class MemorySource:
    path: str
    hpa: int
    size: int


@dataclass(frozen=True)
class MemoryWindow:
    path: str
    gpa: int
    size: int
    source: str
    permissions: str
    boot: bool
    source_offset: int = 0


@dataclass(frozen=True)
class Register:
    address: int
    size: int


@dataclass(frozen=True)
class Device:
    path: str
    model: str
    registers: tuple[Register, ...]
    irq: int | None = None
    priority: int = 0xA0
    irq_edge: bool = False
    group_id: int = 0


@dataclass(frozen=True)
class Passthrough:
    path: str
    host_path: str
    registers: tuple[Register, ...]
    host_registers: tuple[Register, ...]
    host_irq: int | None = None
    guest_irq: int | None = None
    priority: int = 0xA0


@dataclass(frozen=True)
class VM:
    id: int
    vcpus: tuple[VCPU, ...]
    physical_cpus: tuple[int, ...]
    memory: tuple[MemoryWindow, ...]
    devices: tuple[Device, ...]
    tree: Node
    passthrough: tuple[Passthrough, ...] = ()

    @property
    def boot_memory(self) -> MemoryWindow:
        return next(window for window in self.memory if window.boot)


@dataclass(frozen=True)
class Zvisor:
    memories: tuple[MemorySource, ...]
    vms: tuple[VM, ...]


@dataclass(frozen=True)
class HostSnapshot:
    ram_start: int
    ram_size: int
    irq_users: dict[tuple[str, int], tuple[str, ...]]
    active_regs: tuple[tuple[int, int, str], ...]
    vtimer_irq: int | None = None


@dataclass(frozen=True)
class ResourceMap:
    vcpus: dict[str, NodeRef]
    memory: dict[str, NodeRef]
    host_devices: dict[str, NodeRef]
    virt_devices: frozenset[str]
    boot_cpu: int | None


def is_arm_gic(compats: tuple[str, ...] | list[str]) -> bool:
    return "arm,gic" in compats or "arm,gic-v3" in compats


def map_irq(compats: tuple[str, ...] | list[str], cell_type: int | None, irq: int) -> int:
    """Map an interrupt specifier to a linear IRQ number, matching Zephyr gen_defines.py."""
    if is_arm_gic(compats):
        if cell_type == 0:
            return irq + 32
        if cell_type == 1:
            if irq >= 16:
                raise ZvisorError(f"GIC PPI {irq} is outside PPI range 0-15")
            return irq + 16
        raise ZvisorError("unsupported GIC interrupt type")
    return irq


def edt_specifier_irq(specifier) -> tuple[str, int, int] | None:
    controller = specifier.controller
    if controller is None:
        return None
    data = specifier.data
    irq = data.get("irq")
    if not isinstance(irq, int):
        return None
    cell_type = data.get("type")
    if is_arm_gic(controller.compats) and not isinstance(cell_type, int):
        return None
    intid = map_irq(controller.compats, cell_type if isinstance(cell_type, int) else None, irq)
    flags = data.get("flags", 0)
    return controller.path, intid, flags if isinstance(flags, int) else 0


def read_config(path: Path) -> dict[str, str]:
    values: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("CONFIG_") and "=" in line:
            name, value = line.split("=", 1)
            values[name] = value
    return values


def require_uint(value: Any, context: str, maximum: int = UINT64_MAX) -> int:
    if not isinstance(value, int) or isinstance(value, bool) or value < 0 or value > maximum:
        raise ZvisorError(f"{context}: expected an unsigned integer up to {maximum:#x}")
    return value


def check_range(address: int, size: int, context: str) -> None:
    require_uint(address, context)
    require_uint(size, context)
    if size == 0 or size - 1 > UINT64_MAX - address:
        raise ZvisorError(f"{context}: empty or overflowing range")


def source_location(node: dtlib.Node) -> SourceLocation:
    return SourceLocation(node.filename, node.lineno, node.path)


def owner_ref(node: dtlib.Node, boundaries: dict[str, int]) -> NodeRef:
    for path, vm_id in boundaries.items():
        prefix = path.rstrip("/")
        if node.path == path or node.path.startswith(prefix + "/"):
            return NodeRef(vm_id, node.path[len(prefix) :] or "/")
    return NodeRef(None, node.path)


def extract_property(
    prop: dtlib.Property,
    boundaries: dict[str, int],
) -> Property:
    if prop.labels or prop.offset_labels:
        raise ZvisorError(
            f"{prop.filename}:{prop.lineno}: {prop.name}: "
            "property value labels are not supported in VM declarations"
        )
    kind = prop.type
    if kind == dtlib.Type.EMPTY:
        return Property(prop.name, "flag", True)
    if kind in (dtlib.Type.STRING, dtlib.Type.STRINGS):
        return Property(prop.name, "strings", tuple(prop.to_strings()))
    if kind == dtlib.Type.BYTES:
        return Property(prop.name, "bytes", prop.to_bytes().hex())
    if kind == dtlib.Type.PATH:
        return Property(prop.name, "path", (owner_ref(prop.to_path(), boundaries),))
    if kind in (
        dtlib.Type.NUM,
        dtlib.Type.NUMS,
        dtlib.Type.PHANDLE,
        dtlib.Type.PHANDLES,
        dtlib.Type.PHANDLES_AND_NUMS,
    ):
        references = prop.reference_targets
        values = tuple(
            owner_ref(references[offset], boundaries)
            if offset in references
            else int.from_bytes(prop.value[offset : offset + 4], "big")
            for offset in range(0, len(prop.value), 4)
        )
        return Property(prop.name, "cells", values)
    references = prop.reference_targets
    if references:
        raise ZvisorError(
            f"{prop.filename}:{prop.lineno}: {prop.name}: unsupported mixed reference encoding"
        )
    return Property(prop.name, "raw", str(prop))


def extract_node(
    node: dtlib.Node,
    boundaries: dict[str, int],
) -> Node:
    return Node(
        owner_ref(node, boundaries).path,
        tuple(
            extract_property(prop, boundaries)
            for prop in node.props.values()
            if prop.name not in ("phandle", "linux,phandle")
        ),
        tuple(extract_node(child, boundaries) for child in node.nodes.values()),
        source_location(node),
    )


def enabled_nodes(root: Node):
    if root.enabled:
        yield root
        for child in root.children:
            yield from enabled_nodes(child)


def parent_node(node: Node, nodes: dict[str, Node]) -> Node:
    return nodes[node.path.rpartition("/")[0] or "/"]


def one_ref(node: Node, name: str, owner: int | None) -> NodeRef:
    prop = node.prop(name)
    if (
        prop is None
        or not isinstance(prop.value, tuple)
        or len(prop.value) != 1
        or not isinstance(prop.value[0], NodeRef)
        or prop.value[0].vm_id != owner
    ):
        raise node.source.error(f"{name}: expected one reference in the required address space")
    return prop.value[0]


def join_cells(cells: tuple[int, ...]) -> int:
    if not 1 <= len(cells) <= 2:
        raise ZvisorError("address and size must use one or two cells")
    result = 0
    for cell in cells:
        result = (result << 32) | cell
    return result


def registers(node: Node, nodes: dict[str, Node]) -> tuple[Register, ...]:
    prop = node.prop("reg")
    if prop is None:
        return ()
    parent = parent_node(node, nodes)
    address_cells = parent.number("#address-cells", 2)
    size_cells = parent.number("#size-cells", 1)
    if address_cells not in (1, 2) or size_cells not in (1, 2):
        raise node.source.error("memory or MMIO requires address and size cells")
    width = address_cells + size_cells
    values = prop.numbers()
    if not values or len(values) % width:
        raise node.source.error("invalid reg cell count")
    result = []
    for offset in range(0, len(values), width):
        address = join_cells(values[offset : offset + address_cells])
        size = join_cells(values[offset + address_cells : offset + width])
        check_range(address, size, node.path)
        bus = parent
        while bus.path != "/":
            ranges = bus.prop("ranges")
            if ranges is None:
                raise node.source.error(f"{bus.path}: no ranges translation to Guest CPU space")
            outer = parent_node(bus, nodes)
            if ranges.kind != "flag":
                entries = ranges.numbers()
                if not entries:
                    bus = outer
                    continue
                child_count = bus.number("#address-cells", 2)
                parent_count = outer.number("#address-cells", 2)
                length_count = bus.number("#size-cells", 1)
                if any(count not in (1, 2) for count in (child_count, parent_count, length_count)):
                    raise bus.source.error("unsupported ranges cell widths")
                stride = child_count + parent_count + length_count
                if len(entries) % stride:
                    raise bus.source.error("invalid ranges cell count")
                translated = None
                for index in range(0, len(entries), stride):
                    child = join_cells(entries[index : index + child_count])
                    boundary = index + child_count
                    target = join_cells(entries[boundary : boundary + parent_count])
                    length = join_cells(entries[boundary + parent_count : index + stride])
                    check_range(child, length, bus.path)
                    check_range(target, length, bus.path)
                    if child <= address and address - child + size <= length:
                        if translated is not None:
                            raise bus.source.error("ambiguous ranges translation")
                        translated = target + address - child
                if translated is None:
                    raise node.source.error(f"reg does not fit {bus.path} ranges")
                address = translated
            bus = outer
        check_range(address, size, node.path)
        result.append(Register(address, size))
    return tuple(result)


def interrupts(node: Node, nodes: dict[str, Node]) -> tuple[tuple[NodeRef, tuple[int, ...]], ...]:
    direct = node.prop("interrupts")
    extended = node.prop("interrupts-extended")
    if direct is not None and extended is not None:
        raise node.source.error("use either interrupts or interrupts-extended")
    if direct is None and extended is None:
        return ()
    if extended is None:
        parent = node
        while parent.prop("interrupt-parent") is None and parent.path != "/":
            parent = parent_node(parent, nodes)
        refs = parent.prop("interrupt-parent")
        if (
            refs is None
            or refs.kind != "cells"
            or len(refs.value) != 1
            or len(refs.references) != 1
        ):
            raise node.source.error("missing interrupt-parent")
        ref = refs.references[0]
        if ref.path not in nodes:
            raise node.source.error("interrupt-parent is not an enabled node")
        count = nodes[ref.path].number("#interrupt-cells")
        cells = direct.numbers()
        if count <= 0 or len(cells) % count:
            raise node.source.error("invalid interrupt specifier length")
        return tuple((ref, cells[start : start + count]) for start in range(0, len(cells), count))
    if extended.kind == "flag" or not isinstance(extended.value, tuple):
        raise node.source.error("invalid extended interrupt specifier")
    cells = list(extended.value)
    result = []
    while cells:
        ref = cells.pop(0)
        if not isinstance(ref, NodeRef) or ref.path not in nodes:
            raise node.source.error("invalid interrupt controller reference")
        count = nodes[ref.path].number("#interrupt-cells")
        if (
            count <= 0
            or len(cells) < count
            or any(not isinstance(cell, int) or isinstance(cell, bool) for cell in cells[:count])
        ):
            raise node.source.error("invalid extended interrupt specifier")
        result.append((ref, tuple(cells[:count])))
        del cells[:count]
    return tuple(result)


def _existing_mode(path: Path) -> int | None:
    try:
        return path.stat().st_mode & 0o777
    except FileNotFoundError:
        return None


def normalize_dt_name(name: str) -> str:
    base, sep, addr = name.partition("@")
    return f"{base}@{addr.lower()}" if sep else base


def _create_temporary_file(directory: Path, prefix: str) -> tuple[Path, int]:
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
    for _ in range(100):
        candidate = directory / f"{prefix}{secrets.token_hex(6)}"
        try:
            return candidate, os.open(candidate, flags, 0o666)
        except FileExistsError:
            continue
    raise ZvisorError(f"could not create temporary file in {directory}")


def write_if_changed(path: Path, content: str) -> None:
    """Publish one complete output without changing an identical file's timestamp."""
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists() and path.read_text(encoding="utf-8") == content:
        return
    existing_mode = _existing_mode(path)
    temporary, fd = _create_temporary_file(path.parent, path.name + ".")
    try:
        try:
            stream = os.fdopen(fd, "w", encoding="utf-8")
        except BaseException:
            os.close(fd)
            raise
        with stream:
            stream.write(content)
        if existing_mode is not None:
            os.chmod(temporary, existing_mode)
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def write_zvisor(zvisor: Zvisor, path: Path) -> None:
    data = {"schema_version": RESOURCE_SCHEMA_VERSION, "kind": "zvisor", **asdict(zvisor)}
    write_if_changed(path, json.dumps(data, ensure_ascii=False, indent=2) + "\n")


@functools.cache
def _record_fields(record: type) -> tuple[tuple[str, typing.Any], ...]:
    hints = typing.get_type_hints(record)
    return tuple((field.name, hints[field.name]) for field in dataclasses.fields(record))


def _property_value_matches_kind(kind: str, value: typing.Any) -> bool:
    if kind == "flag":
        return value is True
    if kind == "bytes":
        return isinstance(value, str)
    if kind == "raw":
        return isinstance(value, str) or (
            isinstance(value, tuple)
            and len(value) > 1
            and isinstance(value[0], str)
            and all(isinstance(item, NodeRef) for item in value[1:])
        )
    if not isinstance(value, tuple):
        return False
    if kind == "strings":
        return len(value) > 0 and all(isinstance(item, str) for item in value)
    if kind == "path":
        return len(value) == 1 and isinstance(value[0], NodeRef)
    if kind == "cells":
        return all(
            (isinstance(item, int) and not isinstance(item, bool)) or isinstance(item, NodeRef)
            for item in value
        )
    return False


def _validate_property_record(prop: Property, context: str) -> Property:
    if not _property_value_matches_kind(prop.kind, prop.value):
        raise ZvisorError(f"{context}: value does not match property kind {prop.kind!r}")
    return prop


def _decode(kind: typing.Any, value: typing.Any, context: str) -> typing.Any:
    origin = typing.get_origin(kind)
    if origin in (typing.Union, types.UnionType):
        for option in typing.get_args(kind):
            try:
                return _decode(option, value, context)
            except ZvisorError:
                pass
    elif origin is tuple:
        if isinstance(value, list):
            item = typing.get_args(kind)[0]
            return tuple(
                _decode(item, entry, f"{context}[{index}]") for index, entry in enumerate(value)
            )
    elif dataclasses.is_dataclass(kind):
        fields = _record_fields(kind)
        if isinstance(value, dict) and value.keys() == {name for name, _ in fields}:
            record = kind(
                **{name: _decode(hint, value[name], f"{context}.{name}") for name, hint in fields}
            )
            if kind is Property:
                return _validate_property_record(record, context)
            return record
    elif (
        isinstance(kind, type)
        and isinstance(value, kind)
        and not (kind is int and isinstance(value, bool))
    ):
        return value
    raise ZvisorError(f"{context}: expected {kind.__name__ if isinstance(kind, type) else kind}")


def read_zvisor(path: Path) -> Zvisor:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise ZvisorError(f"{path}: invalid JSON: {error}") from error
    if not isinstance(data, dict):
        raise ZvisorError(f"{path}: unsupported ZVisor resource format")
    version = data.pop("schema_version", None)
    kind = data.pop("kind", None)
    if (
        isinstance(version, bool)
        or not isinstance(version, int)
        or version != RESOURCE_SCHEMA_VERSION
        or kind != "zvisor"
    ):
        raise ZvisorError(f"{path}: unsupported ZVisor resource format")
    return _decode(Zvisor, data, f"{path}: zvisor")
