# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import argparse
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR.parents[1] / "dts" / "python-devicetree" / "src"))
sys.path.insert(0, str(SCRIPT_DIR))

import zvisorlib  # noqa: E402


def c_string(value: str) -> str:
    result = []
    for byte in value.encode("utf-8"):
        if byte in (ord('"'), ord("\\")):
            result.append("\\" + chr(byte))
        elif 32 <= byte < 127:
            result.append(chr(byte))
        else:
            result.append(f"\\{byte:03o}")
    return '"' + "".join(result) + '"'


def c_hex(value: int) -> str:
    return f"0x{value:x}"


def permissions(flags: str) -> str:
    names = []
    for flag, name in (("r", "READ"), ("w", "WRITE"), ("x", "EXEC")):
        if flag in flags:
            names.append(f"ZVISOR_REGION_PERM_{name}")
    return " | ".join(names) if names else "0"


def _windows_overlap(a: zvisorlib.MemoryWindow, b: zvisorlib.MemoryWindow) -> bool:
    return a.source_offset < b.source_offset + b.size and b.source_offset < a.source_offset + a.size


def _window_shared(
    window: zvisorlib.MemoryWindow, vm: zvisorlib.VM, vms: list[zvisorlib.VM]
) -> bool:
    return any(
        other.source == window.source and _windows_overlap(window, other)
        for other_vm in vms
        if other_vm is not vm
        for other in other_vm.memory
    )


def _emit_variadic(lines: list[str], head: str, entries: list[str]) -> None:
    lines.append(head)
    for entry_index, entry in enumerate(entries):
        suffix = "," if entry_index + 1 < len(entries) else ""
        lines.append(f"\t{entry}{suffix}")
    lines.append(");")


def emit_vm(
    lines: list[str],
    vm: zvisorlib.VM,
    index: int,
    memories: dict[str, zvisorlib.MemorySource],
    vms: list[zvisorlib.VM],
) -> None:
    # Iterable sections sort by symbol name; resource arrays use numeric order.
    index_width = len(str(len(vms) - 1))
    vm_name = f"zvisor_vm_{index:0{index_width}d}"
    payload = f"zvisor_vm{vm.id}_payload"

    devices = [device for device in vm.devices if device.registers]
    windows = [
        (device_index, reg_index)
        for device_index, device in enumerate(devices)
        for reg_index in range(len(device.registers))
    ]

    lines.append(f"ZVISOR_DT_VM_PREPARE({vm_name}, {payload});")
    lines.append("")

    _emit_variadic(
        lines,
        f"ZVISOR_DT_VCPU_CONFIGS_DEFINE({vm_name},",
        [f"ZVISOR_DT_VCPU_CONFIG({cpu.id}, {cpu.pcpu})" for cpu in vm.vcpus],
    )
    _emit_variadic(
        lines,
        f"ZVISOR_DT_VCPUS_DEFINE({vm_name}, {len(vm.vcpus)},",
        [f"ZVISOR_DT_VCPU_ENTRY({vm_name}, {vcpu_index})" for vcpu_index in range(len(vm.vcpus))],
    )
    lines.append("")

    if devices:
        _emit_variadic(
            lines,
            f"ZVISOR_DT_VDEV_CONFIGS_DEFINE({vm_name},",
            [
                f"ZVISOR_DT_VDEV_CONFIG({device.irq or 0}, {device.priority}, "
                f"{str(device.irq_edge).lower()}, {device.group_id}U)"
                for device in devices
            ],
        )
        _emit_variadic(
            lines,
            f"ZVISOR_DT_VDEVS_DEFINE({vm_name}, {len(devices)},",
            [
                f"ZVISOR_DT_VDEV_ENTRY({vm_name}, {c_string(device.path)},"
                f" {c_string(device.model)}, {device_index})"
                for device_index, device in enumerate(devices)
            ],
        )
        lines.append("")

    if windows:
        _emit_variadic(
            lines,
            f"ZVISOR_DT_VDEV_WINDOWS_DEFINE({vm_name},",
            [
                f"ZVISOR_DT_VDEV_WINDOW({vm_name}, {device_index}, {reg_index})"
                for device_index, reg_index in windows
            ],
        )
        lines.append("")

    if vm.passthrough:
        _emit_variadic(
            lines,
            f"ZVISOR_DT_PASSTHROUGHS_DEFINE({vm_name},",
            [
                f"ZVISOR_DT_PASSTHROUGH({item.host_irq or 0}, {item.guest_irq or 0},"
                f" {item.priority})"
                for item in vm.passthrough
            ],
        )
        lines.append("")

    region_entries = []
    for window in vm.memory:
        memory = memories[window.source]
        region_entries.append(
            f"ZVISOR_DT_REGION_RAM({c_string(window.path)}, {c_hex(window.gpa)}, "
            f"{c_hex(memory.hpa + window.source_offset)}, {c_hex(window.size)}, "
            f"{permissions(window.permissions)}, {str(_window_shared(window, vm, vms)).lower()})"
        )
    window_index = 0
    for device in devices:
        for reg in device.registers:
            region_entries.append(
                f"ZVISOR_DT_REGION_MMIO_EMULATED({vm_name}, {c_string(device.path)}, "
                f"{c_hex(reg.address)}, {c_hex(reg.size)}, {permissions('rw')}, {window_index})"
            )
            window_index += 1
    for item in vm.passthrough:
        for guest_reg, host_reg in zip(item.registers, item.host_registers, strict=True):
            region_entries.append(
                f"ZVISOR_DT_REGION_MMIO_PASSTHROUGH({c_string(item.path)}, "
                f"{c_hex(guest_reg.address)}, {c_hex(host_reg.address)}, "
                f"{c_hex(guest_reg.size)}, {permissions('rw')})"
            )

    _emit_variadic(lines, f"ZVISOR_DT_VADDR_DEFINE({vm_name},", region_entries)
    lines.append("")

    boot_index = next(i for i, cpu in enumerate(vm.vcpus) if cpu.boot)
    vdevs_ptr = f"ZVISOR_DT_VDEVS_PTR({vm_name})" if devices else "NULL"
    vdev_cnt = f"ZVISOR_DT_VDEVS_COUNT({vm_name})" if devices else "0U"
    pt_ptr = f"ZVISOR_DT_PASSTHROUGHS_PTR({vm_name})" if vm.passthrough else "NULL"
    pt_cnt = f"ZVISOR_DT_PASSTHROUGHS_COUNT({vm_name})" if vm.passthrough else "0U"

    lines.append(
        f"ZVISOR_DT_VM_DEFINE({vm_name}, {vm.id}U, {boot_index}U, {vdevs_ptr}, {vdev_cnt}, "
        f"{pt_ptr}, {pt_cnt}, {payload}, {c_hex(vm.boot_memory.gpa)});"
    )
    lines.append("")


def render_vms(resolved: zvisorlib.Zvisor) -> str:
    lines = [
        "/* SPDX-License-Identifier: Apache-2.0 */",
        "/* Generated from the Host devicetree; do not edit. */",
        "/* Include only from subsys/zvisor/vm_dt.c. */",
        "",
    ]
    memories = {memory.path: memory for memory in resolved.memories}
    for index, vm in enumerate(resolved.vms):
        emit_vm(lines, vm, index, memories, list(resolved.vms))
    return "\n".join(lines)


def render_header(resolved: zvisorlib.Zvisor) -> str:
    vcpu_counts = [len(vm.vcpus) for vm in resolved.vms]
    vcpu_initializer = ", ".join(map(str, vcpu_counts)) or "0"
    max_passthrough = max((len(vm.passthrough) for vm in resolved.vms), default=0)
    max_virq = max(
        (sum(1 for device in vm.devices if device.irq is not None) for vm in resolved.vms),
        default=0,
    )
    ivshmem_flat_count = sum(
        1
        for vm in resolved.vms
        for device in vm.devices
        if device.model == zvisorlib.IVSHMEM_FLAT_COMPAT
    )
    lines = [
        "/* SPDX-License-Identifier: Apache-2.0 */",
        "/* Generated from the Host devicetree; do not edit. */",
        "",
        "#ifndef ZEPHYR_ZVISOR_GENERATED_H_",
        "#define ZEPHYR_ZVISOR_GENERATED_H_",
        "",
        f"#define ZVISOR_GENERATED_VM_COUNT {len(resolved.vms)}",
        f"#define ZVISOR_GENERATED_VCPU_COUNT {sum(vcpu_counts)}",
        f"#define ZVISOR_GENERATED_MAX_VCPUS_PER_VM {max(vcpu_counts, default=0)}",
        f"#define ZVISOR_GENERATED_MAX_PASSTHROUGH_PER_VM {max_passthrough}",
        f"#define ZVISOR_GENERATED_MAX_VIRQ_PER_VM {max_virq}",
        f"#define ZVISOR_GENERATED_IVSHMEM_FLAT_COUNT {ivshmem_flat_count}",
        "#define ZVISOR_GENERATED_VM_VCPU_COUNTS { " + vcpu_initializer + " }",
        "",
        "#endif /* ZEPHYR_ZVISOR_GENERATED_H_ */",
        "",
    ]
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(
        description="Generate static ZVisor VM definitions from resolved VM resources.",
        allow_abbrev=False,
    )
    parser.add_argument("--zvisor", type=Path)
    parser.add_argument("--header-out", required=True, type=Path)
    parser.add_argument("--vms-out", required=True, type=Path)
    args = parser.parse_args()
    try:
        resolved = (
            zvisorlib.read_zvisor(args.zvisor)
            if args.zvisor is not None
            else zvisorlib.Zvisor((), ())
        )
        header = render_header(resolved)
        vms = render_vms(resolved)
        zvisorlib.write_if_changed(args.header_out, header)
        zvisorlib.write_if_changed(args.vms_out, vms)
    except (OSError, zvisorlib.ZvisorError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
