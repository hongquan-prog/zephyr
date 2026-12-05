# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import json
import struct
import subprocess
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
GEN_IMAGE_INFO = REPO / "scripts/build/gen_image_info.py"
GEN_ENTRY = REPO / "cmake/modules/zvisor_gen_entry.cmake"
sys.path.insert(0, str(REPO / "scripts/dts/python-devicetree/src"))
sys.path.insert(0, str(REPO / "scripts/zvisor/dts"))

import split  # noqa: E402
import validate  # noqa: E402
import zvisorlib  # noqa: E402
from devicetree import dtlib, edtlib  # noqa: E402

GPA = 0x40000000
CODE = bytes.fromhex("1f 20 03 d5 c0 03 5f d6")  # AArch64 nop; ret
DATA = b"Guest data"
# CODE and DATA at their load offsets, as objcopy -O binary lays them out.
IMAGE = CODE.ljust(16, b"\0") + DATA


def write_resources(directory, ids=(0, 7)):
    """Resolve isolated boot windows and a shared non-executable data page for each VM ID."""
    source = """/dts-v1/;
    / {
        #address-cells = <1>; #size-cells = <1>;
        cpus { #address-cells = <1>; #size-cells = <0>; timebase-frequency = <62500000>; };
        reserved-memory {
            #address-cells = <1>; #size-cells = <1>; ranges;
            data: memory@49000000 { reg = <0x49000000 0x1000>; no-map; };
        };
        zvisor { compatible = "zephyr,zvisor"; #address-cells = <1>; #size-cells = <0>; };
    };
    """
    for cpu, vm_id in enumerate(ids):
        hpa = 0x48000000 + 0x2000 * cpu
        source += f'''
        &{{/cpus}} {{ cpu{cpu}: cpu@{cpu:x} {{
            compatible = "arm,cortex-a53"; device_type = "cpu"; reg = <{cpu}>;
        }}; }};
        &{{/reserved-memory}} {{ ram{cpu}: memory@{hpa:x} {{
            reg = <{hpa:#x} 0x2000>; no-map;
        }}; }};
        &{{/zvisor}} {{ vm@{vm_id:x} {{
            compatible = "zephyr,zvisor-vm"; reg = <{vm_id}>;
            #address-cells = <1>; #size-cells = <1>;
            zephyr,zvisor-vcpus = <&vcpu{cpu} &cpu{cpu}>;
            zephyr,zvisor-boot-cpu = <0>;
            zephyr,zvisor-memory = <&boot{cpu} &ram{cpu}>, <&data{cpu} &data>;
            config {{ zephyr,sram = <&boot{cpu}>; }};
            cpus {{
                #address-cells = <1>; #size-cells = <0>; timebase-frequency = <62500000>;
                vcpu{cpu}: cpu@0 {{
                    compatible = "arm,cortex-a53"; device_type = "cpu"; reg = <0>;
                }};
            }};
            boot{cpu}: memory@40000000 {{
                compatible = "mmio-sram"; device_type = "memory";
                reg = <0x40000000 0x2000>;
            }};
            data{cpu}: memory@50000000 {{
                compatible = "mmio-sram"; device_type = "memory";
                reg = <0x50000000 0x1000>;
            }};
        }}; }};
        '''
    path = directory / "host.dts"
    path.write_text(source, encoding="utf-8")
    bindings = [str(REPO / "dts/bindings")]
    dt = dtlib.DT(str(path))
    vm_input = split.split_dt(dt, bindings)
    edt = edtlib.EDT(str(path), bindings, dt=dt)
    resources = validate.resolve(vm_input, edt)
    path = directory / "zvisor.json"
    zvisorlib.write_zvisor(resources, path)
    return path


@pytest.fixture(scope="module")
def resources(tmp_path_factory):
    return write_resources(tmp_path_factory.mktemp("resources"))


def _elf_header(machine, entry, phnum):
    ident = b"\x7fELF\x02\x01\x01".ljust(16, b"\0")
    return struct.pack(
        "<16sHHIQQQIHHHHHH", ident, 2, machine, 1, entry, 64, 0, 0, 64, 56, phnum, 64, 0, 0
    )


def _segment(p_type, flags, offset, virtual, load, file_size, memory_size):
    return struct.pack("<IIQQQQQQ", p_type, flags, offset, virtual, load, file_size, memory_size, 4)


def write_elf(
    path,
    *,
    machine=183,
    entry=GPA + 4,
    load=GPA,
    virtual=GPA,
    code_flags=5,
    data_addr=0x50000000,
    flags=4,
    data_load=GPA + 16,
    data_size=None,
    data_memsz=0x1000,
):
    """Write a sectionless executable: code at the boot GPA, data relocated elsewhere."""
    data_size = len(DATA) if data_size is None else data_size
    header = _elf_header(machine, entry, 2)
    code = _segment(1, code_flags, 0x100, virtual, load, len(CODE), len(CODE))
    data = _segment(1, flags, 0x108, data_addr, data_load, data_size, data_memsz)
    path.write_bytes((header + code + data).ljust(0x100, b"\0") + CODE + DATA)


def write_info_header(elf_path, header_path):
    """Generate zephyr_image_info.h from an ELF using Zephyr's gen_image_info.py."""
    header_path.parent.mkdir(parents=True, exist_ok=True)
    result = subprocess.run(
        [
            sys.executable,
            str(GEN_IMAGE_INFO),
            "--elf-file",
            str(elf_path),
            "--header-file",
            str(header_path),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == 0, result.stdout + result.stderr
    return header_path


def run_entry(output, **params):
    args = [f"-D{key}={value}" for key, value in params.items()]
    return subprocess.run(
        ["cmake", f"-DOUTPUT={output}", *args, "-P", str(GEN_ENTRY)],
        capture_output=True,
        text=True,
        check=False,
    )


def messages(result):
    return " ".join(result.stderr.split())


def symbols(path):
    lines = path.read_text(encoding="utf-8").splitlines()
    return {
        line.split()[1].rstrip(","): int(line.split()[2], 0)
        for line in lines
        if line.startswith(".set ")
    }


DIRECT = {"BOOT_GPA": hex(GPA), "BOOT_SIZE": "0x2000", "SYMBOL_PREFIX": "guest"}


@pytest.mark.parametrize("direct", [True, False])
def test_entry_and_boot_args(tmp_path, resources, direct):
    elf = tmp_path / "image.elf"
    info = tmp_path / "zephyr_image_info.h"
    binary = tmp_path / "image.bin"
    out = tmp_path / "entry.S"
    write_elf(elf, data_addr=GPA + 0x1000 if direct else 0x50000000)
    write_info_header(elf, info)
    binary.write_bytes(IMAGE)

    contract = DIRECT if direct else {"ZVISOR_JSON": resources, "VM_ID": 7}
    result = run_entry(
        out,
        **contract,
        INFO_HEADER=info,
        BIN=binary,
        BOOT_ARGS="0,0xffffffffffffffff",
    )
    assert result.returncode == 0, result.stderr
    prefix = "guest" if direct else "zvisor_vm7_payload"
    assert symbols(out) == {
        f"{prefix}_entry_gpa": GPA + 4,
        f"{prefix}_boot_arg0": 0,
        f"{prefix}_boot_arg1": 2**64 - 1,
        f"{prefix}_boot_arg2": 0,
        f"{prefix}_boot_arg3": 0,
    }


@pytest.mark.parametrize(
    ("options", "error"),
    [
        ({"entry": GPA + 8}, "executable PT_LOAD"),
        ({"entry": 0x50000000}, "executable PT_LOAD"),
        ({"code_flags": 4}, "executable PT_LOAD"),
        ({"virtual": GPA + 4}, "does not match load address"),
        ({"load": GPA - 4}, "outside boot RAM"),
        ({"load": GPA + 4, "virtual": GPA + 4}, "does not match boot GPA"),
        ({"data_load": GPA + 0x2000}, "outside boot RAM"),
        ({"data_addr": 0x50000000}, "exceeds boot RAM"),
        ({"data_memsz": 0x2000}, "exceeds boot RAM"),
        ({"data_size": 0x2000}, "invalid PT_LOAD"),
    ],
)
def test_invalid_image_info(tmp_path, options, error):
    elf = tmp_path / "guest.elf"
    info = tmp_path / "zephyr_image_info.h"
    binary = tmp_path / "guest.bin"
    out = tmp_path / "entry.S"
    write_elf(elf, **{"data_addr": GPA + 0x1000, **options})
    write_info_header(elf, info)
    binary.write_bytes(IMAGE)
    result = run_entry(out, **DIRECT, INFO_HEADER=info, BIN=binary)
    assert result.returncode != 0 and error in messages(result)
    assert not out.exists()


@pytest.mark.parametrize("options", [{"flags": 5}, {"data_addr": 0x50001000}])
def test_vm_checks_runtime_address_and_permissions(tmp_path, resources, options):
    elf = tmp_path / "guest.elf"
    info = tmp_path / "zephyr_image_info.h"
    binary = tmp_path / "guest.bin"
    write_elf(elf, **options)
    write_info_header(elf, info)
    binary.write_bytes(IMAGE)
    result = run_entry(
        tmp_path / "entry.S", ZVISOR_JSON=resources, VM_ID=0, INFO_HEADER=info, BIN=binary
    )
    assert result.returncode != 0 and "assigned VM RAM" in messages(result)


def test_unknown_vm_is_rejected(tmp_path, resources):
    elf = tmp_path / "guest.elf"
    info = tmp_path / "zephyr_image_info.h"
    binary = tmp_path / "guest.bin"
    write_elf(elf)
    write_info_header(elf, info)
    binary.write_bytes(IMAGE)
    result = run_entry(
        tmp_path / "entry.S", ZVISOR_JSON=resources, VM_ID=1, INFO_HEADER=info, BIN=binary
    )
    assert result.returncode != 0 and "VM 1 does not exist" in messages(result)


@pytest.mark.parametrize(
    ("content", "error"),
    [
        (b"", "BIN size"),
        (bytes(0x2001), "BIN size"),
        (CODE, "BIN length"),
        (IMAGE + b"\0", "BIN length"),
    ],
)
def test_bin_size_must_match_load_range(tmp_path, content, error):
    elf = tmp_path / "guest.elf"
    info = tmp_path / "zephyr_image_info.h"
    binary = tmp_path / "guest.bin"
    out = tmp_path / "entry.S"
    write_elf(elf, data_addr=GPA + 0x1000)
    write_info_header(elf, info)
    binary.write_bytes(content)
    result = run_entry(out, **DIRECT, INFO_HEADER=info, BIN=binary)
    assert result.returncode != 0 and error in messages(result)
    assert not out.exists()


@pytest.mark.parametrize(
    ("params", "error"),
    [
        ({"ZVISOR_JSON": "host.json"}, "requires VM_ID"),
        ({"ZVISOR_JSON": "host.json", "VM_ID": 0, "BOOT_SIZE": 8}, "excludes BOOT_GPA"),
        ({"BOOT_GPA": 0, "BOOT_SIZE": 8}, "requires BOOT_GPA, BOOT_SIZE, and SYMBOL_PREFIX"),
        ({**DIRECT, "VM_ID": 0}, "excludes VM_ID"),
        ({**DIRECT, "SYMBOL_PREFIX": "a-b"}, "valid C identifier"),
        ({**DIRECT, "BOOT_SIZE": 0}, "empty or overflowing"),
        ({**DIRECT, "BOOT_GPA": hex(2**64 - 4)}, "empty or overflowing"),
        ({**DIRECT, "BOOT_GPA": 2, "BOOT_SIZE": str(2**64 - 1)}, "empty or overflowing"),
        ({**DIRECT, "BOOT_ARGS": "1,2,3,4,5"}, "up to four"),
        ({**DIRECT, "BOOT_ARGS": str(2**64)}, "not a uint64"),
    ],
)
def test_contract_arguments(tmp_path, params, error):
    elf = tmp_path / "guest.elf"
    info = tmp_path / "zephyr_image_info.h"
    binary = tmp_path / "guest.bin"
    write_elf(elf, data_addr=GPA + 0x1000)
    write_info_header(elf, info)
    binary.write_bytes(IMAGE)
    result = run_entry(tmp_path / "entry.S", INFO_HEADER=info, BIN=binary, **params)
    assert result.returncode != 0 and error in messages(result)


def test_exact_64bit_address_comparisons_and_upper_half(tmp_path):
    """Full uint64 addresses (>= 2^63 and > 2^53) compare exactly without rounding or overflow."""
    high_base = (1 << 63) + 0x1000
    elf = tmp_path / "high.elf"
    info = tmp_path / "high_info.h"
    binary = tmp_path / "high.bin"
    out = tmp_path / "high_entry.S"
    binary.write_bytes(CODE)

    # Valid upper-half uint64 address (>= 0x8000000000000000) succeeds.
    write_elf(
        elf,
        entry=high_base + 4,
        load=high_base,
        virtual=high_base,
        data_addr=high_base + 0x1000,
        data_load=high_base,
        data_size=0,
        data_memsz=0,
    )
    write_info_header(elf, info)
    res_ok = run_entry(
        out,
        BOOT_GPA=hex(high_base),
        BOOT_SIZE="0x2000",
        SYMBOL_PREFIX="guest",
        INFO_HEADER=info,
        BIN=binary,
    )
    assert res_ok.returncode == 0, res_ok.stderr
    assert symbols(out)["guest_entry_gpa"] == high_base + 4

    # 1-byte mismatch at > 2^63 is caught exactly (no double-precision rounding).
    write_elf(
        elf,
        entry=high_base + 4,
        load=high_base,
        virtual=high_base + 1,
        data_addr=high_base + 0x1000,
        data_load=high_base,
        data_size=0,
        data_memsz=0,
    )
    write_info_header(elf, info)
    res_bad = run_entry(
        tmp_path / "bad_entry.S",
        BOOT_GPA=hex(high_base),
        BOOT_SIZE="0x2000",
        SYMBOL_PREFIX="guest",
        INFO_HEADER=info,
        BIN=binary,
    )
    assert res_bad.returncode != 0 and "does not match load address" in messages(res_bad)

    # Half-open range [4, 2^63) (size = 2^63 - 4) is valid and does not falsely overflow.
    write_elf(
        elf,
        entry=4,
        load=4,
        virtual=4,
        data_addr=0x1000,
        data_load=4,
        data_size=0,
        data_memsz=0,
    )
    write_info_header(elf, info)
    res_half = run_entry(
        tmp_path / "half_entry.S",
        BOOT_GPA="4",
        BOOT_SIZE=str(2**63 - 4),
        SYMBOL_PREFIX="guest",
        INFO_HEADER=info,
        BIN=binary,
    )
    assert res_half.returncode == 0, res_half.stderr
    assert symbols(tmp_path / "half_entry.S")["guest_entry_gpa"] == 4

    # Unaligned entry address is rejected.
    write_elf(
        elf,
        entry=high_base + 1,
        load=high_base,
        virtual=high_base,
        data_addr=high_base + 0x1000,
        data_load=high_base,
        data_size=0,
        data_memsz=0,
    )
    write_info_header(elf, info)
    res_unaligned = run_entry(
        tmp_path / "unaligned_entry.S",
        BOOT_GPA=hex(high_base),
        BOOT_SIZE="0x2000",
        SYMBOL_PREFIX="guest",
        INFO_HEADER=info,
        BIN=binary,
    )
    assert res_unaligned.returncode != 0 and "not 4-byte aligned" in messages(res_unaligned)


def test_relocated_segment_at_top_of_address_space(tmp_path):
    """Only the runtime range spans MEM_SIZE; the load range spans the file bytes."""
    base = 2**64 - 0x2000
    elf = tmp_path / "guest.elf"
    info = tmp_path / "zephyr_image_info.h"
    binary = tmp_path / "guest.bin"
    out = tmp_path / "entry.S"
    # Data loads after the code and runs from GPA + 8 up to UINT64_MAX, so its
    # load address plus MEM_SIZE would exceed UINT64_MAX.
    write_elf(
        elf,
        entry=base + 4,
        load=base,
        virtual=base,
        data_addr=base + 8,
        data_load=base + 16,
        data_memsz=0x2000 - 8,
    )
    write_info_header(elf, info)
    binary.write_bytes(IMAGE)
    result = run_entry(
        out,
        BOOT_GPA=hex(base),
        BOOT_SIZE="0x2000",
        SYMBOL_PREFIX="guest",
        INFO_HEADER=info,
        BIN=binary,
    )
    assert result.returncode == 0, result.stderr
    assert symbols(out)["guest_entry_gpa"] == base + 4


def test_symbol_prefix_naming_a_variable(tmp_path):
    """Quoted arguments are not dereferenced again when they name a variable."""
    elf = tmp_path / "guest.elf"
    info = tmp_path / "zephyr_image_info.h"
    binary = tmp_path / "guest.bin"
    out = tmp_path / "entry.S"
    write_elf(elf, data_addr=GPA + 0x1000)
    write_info_header(elf, info)
    binary.write_bytes(IMAGE)
    result = run_entry(
        out,
        **{**DIRECT, "SYMBOL_PREFIX": "BOOT_ARGS"},
        BOOT_ARGS="",
        INFO_HEADER=info,
        BIN=binary,
    )
    assert result.returncode == 0, result.stderr
    assert symbols(out)["BOOT_ARGS_entry_gpa"] == GPA + 4


def test_rejects_malformed_metadata(tmp_path, resources):
    binary = tmp_path / "guest.bin"
    binary.write_bytes(CODE)

    malformed = tmp_path / "bad_expr.h"
    malformed.write_text(f"#define SEGMENT_NUM 1\n#define IMAGE_ENTRY {hex(GPA)} + 4\n")
    res = run_entry(tmp_path / "entry.S", **DIRECT, INFO_HEADER=malformed, BIN=binary)
    assert res.returncode != 0 and "malformed macro definition" in messages(res)

    duplicate = tmp_path / "dup.h"
    duplicate.write_text(
        f"#define SEGMENT_NUM 1\n#define IMAGE_ENTRY {hex(GPA)}\n"
        f"#define IMAGE_ENTRY {hex(GPA + 4)}\n"
    )
    res = run_entry(tmp_path / "entry.S", **DIRECT, INFO_HEADER=duplicate, BIN=binary)
    assert res.returncode != 0 and "duplicate definition" in messages(res)

    huge_seg = tmp_path / "huge_seg.h"
    huge_seg.write_text(f"#define SEGMENT_NUM 1000000000\n#define IMAGE_ENTRY {hex(GPA)}\n")
    res = run_entry(tmp_path / "entry.S", **DIRECT, INFO_HEADER=huge_seg, BIN=binary)
    assert res.returncode != 0 and "SEGMENT_NUM exceeds" in messages(res)

    bad_json = tmp_path / "bad_schema.json"
    data = json.loads(resources.read_text(encoding="utf-8"))
    data["schema_version"] = 999
    bad_json.write_text(json.dumps(data), encoding="utf-8")
    elf = tmp_path / "guest.elf"
    info = tmp_path / "info.h"
    write_elf(elf)
    write_info_header(elf, info)
    res = run_entry(
        tmp_path / "entry.S", ZVISOR_JSON=bad_json, VM_ID=0, INFO_HEADER=info, BIN=binary
    )
    assert res.returncode != 0 and "unsupported ZVisor resource format" in messages(res)

    bad_boot = tmp_path / "bad_boot.json"
    data = json.loads(resources.read_text(encoding="utf-8"))
    data["vms"][0]["memory"][0]["boot"] = "false"
    bad_boot.write_text(json.dumps(data), encoding="utf-8")
    res = run_entry(
        tmp_path / "entry.S", ZVISOR_JSON=bad_boot, VM_ID=0, INFO_HEADER=info, BIN=binary
    )
    assert res.returncode != 0 and "invalid field types" in messages(res)

    bad_id = tmp_path / "bad_id.json"
    data = json.loads(resources.read_text(encoding="utf-8"))
    data["vms"][0]["id"] = "0"
    bad_id.write_text(json.dumps(data), encoding="utf-8")
    res = run_entry(tmp_path / "entry.S", ZVISOR_JSON=bad_id, VM_ID=0, INFO_HEADER=info, BIN=binary)
    assert res.returncode != 0 and "must be a number" in messages(res)

    trailing = tmp_path / "trailing.json"
    trailing.write_text(resources.read_text(encoding="utf-8") + "trailing", encoding="utf-8")
    res = run_entry(
        tmp_path / "entry.S", ZVISOR_JSON=trailing, VM_ID=0, INFO_HEADER=info, BIN=binary
    )
    assert res.returncode != 0 and "invalid JSON object" in messages(res)


def test_unchanged_output_keeps_its_timestamp(tmp_path):
    elf = tmp_path / "guest.elf"
    info = tmp_path / "zephyr_image_info.h"
    binary = tmp_path / "guest.bin"
    out = tmp_path / "entry.S"
    write_elf(elf, data_addr=GPA + 0x1000)
    write_info_header(elf, info)
    binary.write_bytes(IMAGE)
    assert run_entry(out, **DIRECT, INFO_HEADER=info, BIN=binary).returncode == 0
    stamp = out.stat().st_mtime_ns
    assert run_entry(out, **DIRECT, INFO_HEADER=info, BIN=binary).returncode == 0
    assert out.stat().st_mtime_ns == stamp


def test_non_loadable_segments_are_ignored(tmp_path):
    """Segments with SEGMENT_LOADABLE 0 may lie outside boot RAM and carry no BIN bytes."""
    info = tmp_path / "zephyr_image_info.h"
    binary = tmp_path / "guest.bin"
    out = tmp_path / "entry.S"
    # Metadata gen_image_info.py emits for an LLD image: a read-only PT_LOAD covering only
    # the ELF headers, a writable PT_LOAD without allocated sections, the code, and PT_TLS.
    segments = [
        (0x200000, 0x200000, 0xB0, 0xB0, 4, 0),
        (GPA + 0x1000, GPA + 0x1000, 0, 0x100, 6, 1),
        (GPA, GPA, len(CODE), len(CODE), 5, 1),
        (GPA, GPA, 0, 8, 4, 0),
    ]
    lines = [f"#define SEGMENT_NUM {len(segments)}", f"#define IMAGE_ENTRY {hex(GPA + 4)}"]
    for idx, (lma, vma, size, mem_size, flags, loadable) in enumerate(segments):
        lines += [
            f"#define SEGMENT_LMA_ADDRESS_{idx} {hex(lma)}",
            f"#define SEGMENT_VMA_ADDRESS_{idx} {hex(vma)}",
            f"#define SEGMENT_SIZE_{idx} {hex(size)}",
            f"#define SEGMENT_MEM_SIZE_{idx} {hex(mem_size)}",
            f"#define SEGMENT_FLAGS_{idx} {hex(flags)}",
            f"#define SEGMENT_LOADABLE_{idx} {loadable}",
        ]
    info.write_text("\n".join(lines) + "\n", encoding="utf-8")
    binary.write_bytes(CODE)

    result = run_entry(out, **DIRECT, INFO_HEADER=info, BIN=binary)
    assert result.returncode == 0, result.stderr
    assert symbols(out)["guest_entry_gpa"] == GPA + 4


def test_segment_bin_range_overrides_header_prefix_in_pt_load(tmp_path):
    """BIN load range uses SEGMENT_BIN_* when exported alongside a header-prefixed PT_LOAD."""
    info = tmp_path / "zephyr_image_info.h"
    binary = tmp_path / "guest.bin"
    out = tmp_path / "entry.S"
    # Runtime PT_LOAD starts at GPA, but actual copied BIN starts at GPA + 0x100 with len(CODE).
    info.write_text(
        "\n".join(
            [
                "#define SEGMENT_NUM 1",
                f"#define IMAGE_ENTRY {hex(GPA + 0x100)}",
                f"#define SEGMENT_LMA_ADDRESS_0 {hex(GPA)}",
                f"#define SEGMENT_VMA_ADDRESS_0 {hex(GPA)}",
                f"#define SEGMENT_SIZE_0 {hex(0x100 + len(CODE))}",
                f"#define SEGMENT_MEM_SIZE_0 {hex(0x100 + len(CODE))}",
                "#define SEGMENT_FLAGS_0 0x5",
                "#define SEGMENT_LOADABLE_0 1",
                f"#define SEGMENT_BIN_LMA_ADDRESS_0 {hex(GPA + 0x100)}",
                f"#define SEGMENT_BIN_SIZE_0 {hex(len(CODE))}",
            ]
        )
        + "\n",
        encoding="utf-8",
    )
    binary.write_bytes(CODE)

    # Rejects when boot GPA is GPA (0x40000000) instead of actual BIN base (0x40000100).
    res = run_entry(out, **DIRECT, INFO_HEADER=info, BIN=binary)
    assert res.returncode != 0 and "does not match boot GPA" in messages(res)

    # Rejects when IMAGE_ENTRY lies outside SEGMENT_BIN_LMA_ADDRESS_0..+BIN_SIZE.
    shifted = info.read_text(encoding="utf-8").replace(
        f"#define SEGMENT_BIN_LMA_ADDRESS_0 {hex(GPA + 0x100)}",
        f"#define SEGMENT_BIN_LMA_ADDRESS_0 {hex(GPA)}",
    )
    info.write_text(shifted, encoding="utf-8")
    res_uncovered = run_entry(out, **DIRECT, INFO_HEADER=info, BIN=binary)
    assert res_uncovered.returncode != 0 and "outside every executable" in messages(res_uncovered)

    # Accepts when SEGMENT_BIN_LMA_ADDRESS_0 matches boot GPA and covers IMAGE_ENTRY.
    info.write_text(
        shifted.replace(
            f"#define IMAGE_ENTRY {hex(GPA + 0x100)}",
            f"#define IMAGE_ENTRY {hex(GPA)}",
        ),
        encoding="utf-8",
    )
    res_ok = run_entry(out, **DIRECT, INFO_HEADER=info, BIN=binary)
    assert res_ok.returncode == 0, res_ok.stderr

    # Rejects when SEGMENT_BIN_* lies outside the segment's [LMA, LMA + file_size) range.
    outside_elf = "\n".join(
        [
            "#define SEGMENT_NUM 1",
            f"#define IMAGE_ENTRY {hex(GPA)}",
            f"#define SEGMENT_LMA_ADDRESS_0 {hex(GPA + 0x100)}",
            f"#define SEGMENT_VMA_ADDRESS_0 {hex(GPA + 0x100)}",
            f"#define SEGMENT_SIZE_0 {hex(len(CODE))}",
            f"#define SEGMENT_MEM_SIZE_0 {hex(len(CODE))}",
            "#define SEGMENT_FLAGS_0 0x5",
            "#define SEGMENT_LOADABLE_0 1",
            f"#define SEGMENT_BIN_LMA_ADDRESS_0 {hex(GPA)}",
            f"#define SEGMENT_BIN_SIZE_0 {hex(len(CODE))}",
        ]
    )
    info.write_text(outside_elf + "\n", encoding="utf-8")
    res_outside = run_entry(tmp_path / "outside.S", **DIRECT, INFO_HEADER=info, BIN=binary)
    assert res_outside.returncode != 0 and "exceeds PT_LOAD file range" in messages(res_outside)


def test_decimal_chunk_preserves_internal_zeros(tmp_path):
    """Decimal 64-bit parsing keeps zeros inside chunks starting with leading zeros."""
    gpa = 1000000000104  # 9-digit split: "100000000" + "0104" (4-byte aligned)
    elf = tmp_path / "dec.elf"
    info = tmp_path / "dec_info.h"
    binary = tmp_path / "dec.bin"
    out = tmp_path / "entry.S"
    binary.write_bytes(CODE)
    write_elf(
        elf,
        entry=gpa,
        load=gpa,
        virtual=gpa,
        data_addr=gpa + 0x1000,
        data_load=gpa,
        data_size=0,
        data_memsz=0,
    )
    write_info_header(elf, info)
    res = run_entry(
        out,
        INFO_HEADER=info,
        BIN=binary,
        BOOT_GPA=str(gpa),
        BOOT_SIZE=str(0x200000),
        SYMBOL_PREFIX="zvisor_dec",
    )
    assert res.returncode == 0, res.stderr
    assert symbols(out)["zvisor_dec_entry_gpa"] == gpa
