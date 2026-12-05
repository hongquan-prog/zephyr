# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

from devicetree import edtlib
from extract import (
    build_host_snapshot,
    edt_timebase,
    guest_timebase,
    host_contiguous_cpu_regs,
    parse_resource_map,
)
from zvisorlib import (
    UINT64_MAX,
    VCPU,
    VM,
    VM_COMPAT,
    VM_MAP_PROPS,
    Device,
    HostSnapshot,
    MemorySource,
    MemoryWindow,
    Node,
    NodeRef,
    Passthrough,
    Register,
    VmInput,
    Zvisor,
    ZvisorError,
    ZvisorInput,
    check_range,
    edt_specifier_irq,
    enabled_nodes,
    interrupts,
    is_arm_gic,
    join_cells,
    map_irq,
    one_ref,
    parent_node,
    registers,
    require_uint,
)

_REGION_ALIGNMENT = 4096


def validate_overlaps(ranges: list[tuple[int, int, str]]) -> None:
    ordered = sorted(ranges)
    for previous, current in zip(ordered, ordered[1:], strict=False):
        if current[0] < previous[0] + previous[1]:
            raise ZvisorError(f"{current[2]} overlaps {previous[2]}")


def validate_vm_windows(vm: VM) -> None:
    by_source: dict[str, list[tuple[int, int, str]]] = {}
    for window in vm.memory:
        by_source.setdefault(window.source, []).append(
            (window.source_offset, window.size, window.path)
        )
    for ranges in by_source.values():
        ordered = sorted(ranges)
        for previous, current in zip(ordered, ordered[1:], strict=False):
            if current[0] < previous[0] + previous[1]:
                raise ZvisorError(
                    f"{current[2]} overlaps {previous[2]} in the same Host reservation"
                )


def validate_sharing(users: dict[str, list[MemoryWindow]]) -> None:
    for source, windows in users.items():
        for index, first in enumerate(windows):
            for second in windows[index + 1 :]:
                if (
                    first.source_offset < second.source_offset + second.size
                    and second.source_offset < first.source_offset + first.size
                    and (first.boot or second.boot)
                ):
                    raise ZvisorError(f"{source}: boot memory cannot be shared")


def validate_passthrough_host_ranges(
    vms: list[VM] | tuple[VM, ...], sources: dict[str, MemorySource]
) -> None:
    reserved = [
        (sources[window.source].hpa + window.source_offset, window.size, window.path)
        for vm in vms
        for window in vm.memory
    ]
    passthrough = [
        (reg.address, reg.size, item.path)
        for vm in vms
        for item in vm.passthrough
        for reg in item.host_registers
    ]
    validate_overlaps(passthrough)
    for address, size, path in passthrough:
        for other_address, other_size, other_path in reserved:
            if address < other_address + other_size and other_address < address + size:
                raise ZvisorError(f"{path} overlaps {other_path}")


def _validate_vm_irqs(root: Node, devices: list[Device], passthrough: list[Passthrough]) -> None:
    intid_owner: dict[int, str] = {}
    for device in devices:
        if device.irq is None:
            continue
        if device.irq in intid_owner:
            raise root.source.error("Guest INTID is assigned twice")
        intid_owner[device.irq] = device.path
    for item in passthrough:
        if item.guest_irq in intid_owner:
            raise root.source.error("Guest INTID is assigned twice")
        if item.guest_irq is not None:
            intid_owner[item.guest_irq] = item.path


def _validate_cross_vm(
    vms: list[VM] | tuple[VM, ...],
    sources: dict[str, MemorySource],
    users: dict[str, list[MemoryWindow]],
) -> None:
    cpu_owner: dict[int, int] = {}
    for vm in vms:
        for pcpu in vm.physical_cpus:
            previous = cpu_owner.get(pcpu)
            if previous is not None:
                raise ZvisorError(
                    f"physical CPU {pcpu} is assigned to VM {previous} and VM {vm.id}"
                )
            cpu_owner[pcpu] = vm.id

    host_irq_owner: dict[int, tuple[int, str]] = {}
    for vm in vms:
        for item in vm.passthrough:
            if item.host_irq is None:
                continue
            previous = host_irq_owner.get(item.host_irq)
            if previous is not None:
                raise ZvisorError(
                    f"physical INTID {item.host_irq} is assigned to VM {previous[0]} "
                    f"({previous[1]}) and VM {vm.id} ({item.path})"
                )
            host_irq_owner[item.host_irq] = (vm.id, item.path)

    for vm in vms:
        validate_vm_windows(vm)
    validate_sharing(users)
    validate_overlaps([(memory.hpa, memory.size, memory.path) for memory in sources.values()])
    validate_passthrough_host_ranges(vms, sources)


def _guest_irq_specifier(node: Node, nodes: dict[str, Node]) -> tuple[Node, int, int, int] | None:
    specifiers = interrupts(node, nodes)
    if not specifiers:
        return None
    if len(specifiers) != 1:
        raise node.source.error("device IRQ routing requires one interrupt specifier")
    ref, cells = specifiers[0]
    controller = nodes[ref.path]
    if (
        not controller.virtualized
        or not controller.enabled
        or not controller.boolean("interrupt-controller")
    ):
        raise node.source.error("device IRQ requires an enabled virtual interrupt controller")
    compats = controller.strings("compatible")
    if is_arm_gic(compats):
        if len(cells) != 4:
            raise node.source.error("GIC interrupt requires a 4-cell specifier")
        require_uint(cells[3], node.path, 0xFF)
        return controller, map_irq(compats, cells[0], cells[1]), cells[2], cells[3]
    if not cells:
        raise node.source.error("interrupt specifier cannot be empty")
    flags = cells[1] if len(cells) > 1 else 0
    priority = cells[2] if len(cells) > 2 else 0xA0
    require_uint(priority, node.path, 0xFF)
    return controller, cells[0], flags, priority


def _resolve_vcpus(
    root: Node,
    guest_cpus: Node,
    host_edt: edtlib.EDT,
    vcpu_map: dict[str, NodeRef],
    boot_cpu: int | None,
) -> tuple[tuple[VCPU, ...], tuple[int, ...]]:
    if guest_cpus.number("#size-cells") != 0:
        raise guest_cpus.source.error("cpus requires #size-cells = <0>")
    host_cpus = {node.path for node in host_edt.cpus if node.status == "okay"}
    vcpus: list[VCPU] = []
    for cpu in guest_cpus.children:
        if not cpu.enabled:
            continue
        if cpu.strings("device_type") != ("cpu",):
            if cpu.path.rsplit("/", 1)[1].startswith("cpu@"):
                raise cpu.source.error("expected device_type = cpu")
            continue
        cpu_reg = cpu.prop("reg")
        if cpu_reg is None or len(cpu_reg.numbers()) != guest_cpus.number("#address-cells", 2):
            raise cpu.source.error("invalid CPU reg")
        cpu_id = require_uint(join_cells(cpu_reg.numbers()), cpu.path, UINT64_MAX)
        reference = vcpu_map.get(cpu.path)
        if reference is None:
            raise cpu.source.error("vCPU requires a Host CPU mapping in zephyr,zvisor-vcpus")
        phys_cpu = host_edt.get_node(reference.path)
        if (
            phys_cpu is None
            or reference.path not in host_cpus
            or phys_cpu.status not in ("okay", "ok")
            or phys_cpu.parent is None
            or phys_cpu.parent.path != "/cpus"
            or "device_type" not in phys_cpu._node.props
            or tuple(phys_cpu._node.props["device_type"].to_strings()) != ("cpu",)
            or len(phys_cpu.regs) != 1
            or phys_cpu.regs[0].addr is None
        ):
            raise cpu.source.error("physical CPU is not enabled in the Host")
        pcpu = require_uint(phys_cpu.regs[0].addr, reference.path, UINT64_MAX)
        timebase = guest_timebase(cpu, guest_cpus)
        host_tb = edt_timebase(phys_cpu)
        if host_tb is not None and timebase != host_tb:
            raise cpu.source.error(
                f"timebase-frequency {timebase} differs from Host counter {host_tb}"
            )
        vcpus.append(
            VCPU(
                cpu_id,
                pcpu,
                cpu_id == (0 if boot_cpu is None else boot_cpu),
            )
        )
    if not vcpus or len({cpu.id for cpu in vcpus}) != len(vcpus):
        raise root.source.error("missing or duplicate vCPUs")
    if sum(cpu.boot for cpu in vcpus) != 1:
        raise root.source.error("one boot vCPU is required")
    if len({cpu.pcpu for cpu in vcpus}) != len(vcpus):
        raise root.source.error("two vCPUs share one physical CPU")
    return tuple(vcpus), tuple(cpu.pcpu for cpu in vcpus)


def _resolve_emulated_device(node: Node, nodes: dict[str, Node], vcpu_count: int) -> Device:
    compatibles = node.strings("compatible")
    if not compatibles:
        raise node.source.error("virtual device requires a compatible string")
    model = compatibles[0]
    regs = registers(node, nodes)
    if is_arm_gic(compatibles):
        if node.prop("redistributor-regions") is not None and (
            node.number("redistributor-regions") != 1
        ):
            raise node.source.error("GICv3 emulator requires redistributor-regions = <1>")
        if node.prop("redistributor-stride") is not None and (
            len(regs) < 2 or node.number("redistributor-stride") * vcpu_count != regs[1].size
        ):
            raise node.source.error("GICv3 redistributor-stride does not match GICR window size")
    irq, priority = None, 0xA0
    if regs:
        specifier = _guest_irq_specifier(node, nodes)
        if specifier is not None:
            _, irq, _, priority = specifier
    else:
        interrupts(node, nodes)
    return Device(node.path, model, regs, irq=irq, priority=priority)


def _resolve_passthrough_irq(
    node: Node,
    host: edtlib.Node,
    host_edt: edtlib.EDT,
    nodes: dict[str, Node],
    host_snapshot: HostSnapshot,
    devices: list[Device],
    passthrough: list[Passthrough],
    host_path: str,
) -> tuple[int, int, int, int, int]:
    guest_specifier = _guest_irq_specifier(node, nodes)
    if guest_specifier is None:
        raise node.source.error("passthrough device requires one Guest interrupt")
    guest_controller, guest_intid, guest_flags, priority = guest_specifier
    if len(host.interrupts) != 1:
        raise node.source.error("passthrough device requires one Host interrupt")
    host_specifier = host.interrupts[0]
    host_controller = host_specifier.controller
    guest_compats = set(guest_controller.strings("compatible"))
    if host_controller is None or guest_compats.isdisjoint(host_controller.compats):
        raise node.source.error(
            "passthrough Host interrupt controller does not match Guest interrupt controller"
        )
    if host_controller.status not in ("okay", "ok"):
        raise node.source.error("passthrough Host interrupt controller is not enabled")
    chosen_intc = host_edt.chosen_node("zephyr,intc")
    if (
        chosen_intc is not None
        and chosen_intc.status in ("okay", "ok")
        and (set(chosen_intc.compats) & guest_compats)
    ):
        if host_controller.path != chosen_intc.path:
            raise node.source.error(
                "passthrough Host interrupt must target the chosen Host interrupt controller"
            )
    else:
        enabled_intcs = [
            ctrl
            for ctrl in host_edt.nodes
            if ctrl.status in ("okay", "ok")
            and "interrupt-controller" in ctrl._node.props
            and not guest_compats.isdisjoint(ctrl.compats)
        ]
        if len(enabled_intcs) != 1 or enabled_intcs[0].path != host_controller.path:
            raise node.source.error(
                "passthrough Host interrupt controller cannot be uniquely identified"
            )
    mapped = edt_specifier_irq(host_specifier)
    if mapped is None:
        raise node.source.error("passthrough Host interrupt has invalid specifier")
    ctrl_path, host_irq, host_flags = mapped
    if host_flags != guest_flags:
        raise node.source.error("passthrough Host and Guest interrupt flags differ")
    other_users = [
        user for user in host_snapshot.irq_users.get((ctrl_path, host_irq), ()) if user != host_path
    ]
    if other_users:
        raise node.source.error("passthrough Host INTID is used by an enabled Host device")
    for other in passthrough:
        if other.host_irq == host_irq:
            raise node.source.error("passthrough Host INTID is assigned twice")
    for device in devices:
        if device.irq == guest_intid:
            raise node.source.error("passthrough Guest INTID collides with an emulated device")
    return host_irq, guest_intid, priority, host_flags, guest_flags


def _resolve_passthrough_device(
    node: Node,
    nodes: dict[str, Node],
    host_edt: edtlib.EDT,
    host_snapshot: HostSnapshot,
    devices: list[Device],
    passthrough: list[Passthrough],
    reference: NodeRef,
) -> Passthrough:
    if node.virtualized:
        raise node.source.error("device cannot be both virtualized and passthrough")
    host = host_edt.get_node(reference.path)
    if host is None or host.status != "disabled":
        raise node.source.error("passthrough Host device must be disabled")
    if any(name in host._node.props for name in ("dmas", "dma-ranges", "iommus")):
        raise node.source.error("passthrough Host device has DMA resources")
    guest_regs = registers(node, nodes)
    translated_host_regs = host_contiguous_cpu_regs(host)
    if translated_host_regs is None:
        raise node.source.error(
            "passthrough Host register is not mapped to a contiguous CPU physical range"
        )
    host_regs = tuple(Register(addr, size) for addr, size in translated_host_regs)
    if not guest_regs or len(guest_regs) != len(host_regs):
        raise node.source.error("passthrough register windows do not match")
    for guest_reg, host_reg in zip(guest_regs, host_regs, strict=True):
        check_range(guest_reg.address, guest_reg.size, node.path)
        check_range(host_reg.address, host_reg.size, reference.path)
        if (
            host_snapshot.ram_size
            and host_reg.address < host_snapshot.ram_start + host_snapshot.ram_size
            and host_snapshot.ram_start < host_reg.address + host_reg.size
        ):
            raise node.source.error("passthrough Host register overlaps managed Host RAM")
        for active_addr, active_size, active_path in host_snapshot.active_regs:
            if (
                host_reg.address < active_addr + active_size
                and active_addr < host_reg.address + host_reg.size
            ):
                raise node.source.error(
                    f"passthrough Host register overlaps active Host device {active_path}"
                )
        if guest_reg.size != host_reg.size:
            raise node.source.error("passthrough window sizes differ")
        if (
            guest_reg.address % _REGION_ALIGNMENT
            or guest_reg.size % _REGION_ALIGNMENT
            or host_reg.address % _REGION_ALIGNMENT
        ):
            raise node.source.error("passthrough window is not page aligned")

    host_irq, guest_irq, priority, _, _ = _resolve_passthrough_irq(
        node, host, host_edt, nodes, host_snapshot, devices, passthrough, reference.path
    )
    return Passthrough(
        node.path,
        reference.path,
        guest_regs,
        host_regs,
        host_irq,
        guest_irq,
        priority,
    )


def _resolve_memory_window(
    node: Node,
    nodes: dict[str, Node],
    boot_path: str,
    host_edt: edtlib.EDT,
    host_snapshot: HostSnapshot,
    reference: NodeRef,
) -> tuple[MemoryWindow, MemorySource]:
    if (
        node.strings("device_type") != ("memory",)
        and "mmio-sram" not in node.strings("compatible")
        and parent_node(node, nodes).path != "/reserved-memory"
    ):
        raise node.source.error("Host memory references require a memory window")
    if not reference.path.startswith("/reserved-memory/"):
        raise node.source.error("memory source must be Host reserved-memory")
    host = host_edt.get_node(reference.path)
    host_regs = host_contiguous_cpu_regs(host) if host is not None else None
    if host is None or host_regs is None or len(host_regs) != 1:
        raise node.source.error("Host memory source has no single physical range")
    if host.status not in ("okay", "ok", "reserved"):
        raise node.source.error("Host memory source is disabled")
    source_path = "/reserved-memory/" + reference.path.split("/")[2]
    storage = host_edt.get_node(source_path)
    storage_regs = host_contiguous_cpu_regs(storage) if storage is not None else None
    if storage is None or storage_regs is None or len(storage_regs) != 1:
        raise node.source.error("Host memory storage has no single physical range")
    hpa, capacity = storage_regs[0]
    check_range(hpa, capacity, reference.path)
    selected_hpa, selected_size = host_regs[0]
    check_range(selected_hpa, selected_size, reference.path)
    source_offset = selected_hpa - hpa
    if source_offset < 0 or source_offset + selected_size > capacity:
        raise node.source.error("selected Host window lies outside its memory storage")
    if (
        host_snapshot.ram_size
        and hpa < host_snapshot.ram_start + host_snapshot.ram_size
        and host_snapshot.ram_start < hpa + capacity
    ):
        raise node.source.error(
            "Guest reservation overlaps the managed Host RAM; "
            "carve it out of the Host SRAM configuration"
        )
    regs = registers(node, nodes)
    if len(regs) != 1 or regs[0].size > selected_size:
        raise node.source.error("Guest memory window exceeds its Host source")
    reg = regs[0]
    boot = node.path == boot_path
    permissions = "rwx" if boot else "rw"
    if any(value % _REGION_ALIGNMENT for value in (selected_hpa, reg.address, reg.size)):
        raise node.source.error("memory window is not aligned to the Host region size")
    window = MemoryWindow(
        node.path, reg.address, reg.size, source_path, permissions, boot, source_offset
    )
    return window, MemorySource(source_path, hpa, capacity)


def _resolve_vm(
    raw: VmInput,
    host_edt: edtlib.EDT,
    host_snapshot: HostSnapshot,
    sources: dict[str, MemorySource],
    users: dict[str, list[MemoryWindow]],
) -> VM:
    root = raw.root
    if (
        not root.enabled
        or VM_COMPAT not in root.strings("compatible")
        or any(root.number(name) not in (1, 2) for name in ("#address-cells", "#size-cells"))
    ):
        raise root.source.error("VM requires an enabled root with 1 or 2 address/size cells")

    rmap = parse_resource_map(root, raw.id, host_edt)
    nodes = {node.path: node for node in enabled_nodes(root)}
    for node in nodes.values():
        for prop in node.properties:
            if node.path == "/" and prop.name in VM_MAP_PROPS:
                continue
            if any(ref.vm_id is None for ref in prop.references):
                raise node.source.error(f"{prop.name}: unsupported Host reference in Guest tree")

    guest_cpus = nodes.get("/cpus")
    if guest_cpus is None or not guest_cpus.enabled:
        raise root.source.error("VM requires a native cpus node")
    vcpus, physical_cpus = _resolve_vcpus(root, guest_cpus, host_edt, rmap.vcpus, rmap.boot_cpu)

    config = nodes.get("/config")
    chosen = nodes.get("/chosen")
    boot_source = (
        config if config is not None and config.prop("zephyr,sram") is not None else chosen
    )
    if boot_source is None:
        raise root.source.error("VM requires config/zephyr,sram for its boot memory")
    boot_path = one_ref(boot_source, "zephyr,sram", raw.id).path

    windows: list[MemoryWindow] = []
    devices: list[Device] = []
    passthrough: list[Passthrough] = []
    occupied: list[tuple[int, int, str]] = []

    for node in enabled_nodes(root):
        if node.path in rmap.host_devices:
            item = _resolve_passthrough_device(
                node,
                nodes,
                host_edt,
                host_snapshot,
                devices,
                passthrough,
                rmap.host_devices[node.path],
            )
            passthrough.append(item)
            occupied.extend((reg.address, reg.size, node.path) for reg in item.registers)
            continue

        mapped_memory = False
        if node.path in rmap.memory:
            window, source = _resolve_memory_window(
                node,
                nodes,
                boot_path,
                host_edt,
                host_snapshot,
                rmap.memory[node.path],
            )
            windows.append(window)
            sources[source.path] = source
            users.setdefault(source.path, []).append(window)
            occupied.append((window.gpa, window.size, node.path))
            mapped_memory = True

        if node.path in rmap.virt_devices:
            if mapped_memory:
                raise node.source.error(
                    "memory backing and virtualization cannot describe the same node"
                )
            device = _resolve_emulated_device(node, nodes, len(vcpus))
            devices.append(device)
            occupied.extend((reg.address, reg.size, node.path) for reg in device.registers)
        elif (
            node.prop("reg") is not None
            and not mapped_memory
            and node.path != "/"
            and not node.path.startswith("/cpus/")
        ):
            raise node.source.error("addressable device requires an explicit resource assignment")

    if sum(window.boot for window in windows) != 1:
        raise root.source.error("config boot memory must reference a Host memory source")
    if len({device.model for device in devices}) != len(devices):
        raise root.source.error("current backends support one instance of each emulated model")
    _validate_vm_irqs(root, devices, passthrough)
    validate_overlaps(occupied)
    return VM(
        raw.id,
        vcpus,
        physical_cpus,
        tuple(windows),
        tuple(devices),
        root,
        tuple(passthrough),
    )


def resolve(vm_input: ZvisorInput, host_edt: edtlib.EDT) -> Zvisor:
    if not vm_input.vms:
        return Zvisor((), ())
    snapshot = build_host_snapshot(host_edt)
    sources: dict[str, MemorySource] = {}
    users: dict[str, list[MemoryWindow]] = {}
    vms = [_resolve_vm(raw, host_edt, snapshot, sources, users) for raw in vm_input.vms]
    _validate_cross_vm(vms, sources, users)
    return Zvisor(tuple(sources[path] for path in sorted(sources)), tuple(vms))


def _guest_properties(vm: VM) -> dict[str, dict]:
    properties = {}
    cpus = next(node for node in vm.tree.children if node.path == "/cpus")
    timebase = cpus.prop("timebase-frequency")
    for node in enabled_nodes(vm.tree):
        values = {}
        for prop in node.properties:
            if (
                prop.name == "status"
                or (node.path == "/" and prop.name in VM_MAP_PROPS | {"reg", "model"})
                or (node.path == "/cpus" and prop.name == "timebase-frequency")
            ):
                continue
            value = prop.value
            if prop.references:
                value = tuple(item.path if isinstance(item, NodeRef) else item for item in value)
            kind = "path" if node.path == "/config" and len(prop.references) == 1 else prop.kind
            values[prop.name] = (kind, value)
        if timebase is not None and node.strings("device_type") == ("cpu",):
            values.setdefault("timebase-frequency", (timebase.kind, timebase.value))
        properties["/chosen" if node.path == "/config" else node.path] = values
    return properties


def _canonical_resource_contract(vm: VM) -> tuple:
    memory = tuple(sorted((w.path, w.gpa, w.size, w.permissions, w.boot) for w in vm.memory))
    devices = tuple(sorted((d.path, d.model, d.registers, d.irq, d.priority) for d in vm.devices))
    passthrough = tuple(
        sorted((p.path, p.registers, p.guest_irq, p.priority) for p in vm.passthrough)
    )
    return memory, devices, passthrough


def validate_shared_vms(zvisor: Zvisor, vm_ids: list[int] | tuple[int, ...]) -> None:
    by_id = {vm.id: vm for vm in zvisor.vms}
    missing = [vm_id for vm_id in vm_ids if vm_id not in by_id]
    if missing:
        raise ZvisorError(f"VM {missing[0]} does not exist")
    if len(vm_ids) < 2:
        return
    primary = by_id[vm_ids[0]]
    primary_sig = _guest_properties(primary)
    primary_contract = _canonical_resource_contract(primary)
    primary_boot = next(cpu.id for cpu in primary.vcpus if cpu.boot)
    for vm_id in vm_ids[1:]:
        peer = by_id[vm_id]
        peer_boot = next(cpu.id for cpu in peer.vcpus if cpu.boot)
        if peer_boot != primary_boot:
            raise ZvisorError(
                f"VM {peer.id} boot vCPU {peer_boot} differs from shared primary "
                f"VM {primary.id} boot vCPU {primary_boot}"
            )
        peer_sig = _guest_properties(peer)
        all_paths = sorted(set(primary_sig) | set(peer_sig))
        for path in all_paths:
            if path not in primary_sig or path not in peer_sig:
                raise ZvisorError(
                    f"VM {peer.id} Guest hardware differs from VM {primary.id} at {path}"
                )
            if primary_sig[path] != peer_sig[path]:
                raise ZvisorError(
                    f"VM {peer.id} Guest hardware properties differ from VM {primary.id} at {path}"
                )
        if _canonical_resource_contract(peer) != primary_contract:
            raise ZvisorError(
                f"VM {peer.id} Guest resource permissions or devices differ from VM {primary.id}"
            )
