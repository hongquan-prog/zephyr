# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

import pickle
import subprocess
import sys
from pathlib import Path

import pytest
from test_gen_image_entry import IMAGE, write_elf, write_info_header
from test_zvisor_cmake import build_target, configure, host_project, messages
from test_zvisorlib import REPO, resolve

sys.path.insert(0, str(REPO / "scripts/dts/python-devicetree/src"))
sys.path.insert(0, str(REPO / "scripts/zvisor/dts"))

import validate  # noqa: E402
import zvisorlib  # noqa: E402
from devicetree import edtlib  # noqa: E402

IVSHMEM = REPO / "tests/subsys/zvisor/shmem/ivshmem_flat"
MULTI_VM = REPO / "samples/subsys/zvisor/multi_vm"


def preprocess(board, overlay, changes):
    return subprocess.run(
        [
            "cc",
            "-E",
            "-P",
            "-x",
            "assembler-with-cpp",
            "-nostdinc",
            "-undef",
            "-I",
            REPO / "include",
            "-I",
            REPO / "dts",
            "-I",
            REPO / "dts/common",
            "-include",
            board,
            "-include",
            overlay,
            "-",
        ],
        input=changes,
        capture_output=True,
        text=True,
        check=True,
    ).stdout


def example(tmp_path, app, guest_changes="", host_changes=""):
    bindings = app / "guest/dts/bindings"
    # Each example targets one qemu_cortex_a53 EL2 variant through its board overlay.
    (overlay,) = (app / "boards").glob("qemu_cortex_a53_qemu_cortex_a53_*.overlay")
    host = preprocess(
        REPO / "boards/qemu/cortex_a53" / f"{overlay.stem}.dts",
        overlay,
        host_changes,
    )
    resources = resolve(
        tmp_path,
        host,
        bindings=bindings if bindings.is_dir() else None,
    )
    guest = tmp_path / "guest.dts"
    guest.write_text(
        preprocess(
            REPO / "boards/zvisor/zvisor_vm/zvisor_vm.dts",
            app / "guest/boards/zvisor_vm.overlay",
            guest_changes,
        ),
        encoding="utf-8",
    )
    dirs = [str(REPO / "dts/bindings")]
    if bindings.is_dir():
        dirs.append(str(bindings))
    edt = edtlib.EDT(str(guest), dirs)
    settings = {"CONFIG_NUM_IRQS": "220", **zvisorlib.read_config(app / "guest/prj.conf")}
    if settings.get("CONFIG_SMP") == "y":
        settings.setdefault("CONFIG_PM_CPU_OPS_PSCI", "y")
    return resources, edt, settings


@pytest.mark.parametrize(
    ("app", "changes", "error"),
    [
        pytest.param(
            IVSHMEM,
            '&{/ivshmem@a000000} { reg-names = "shmem", "mmr"; };',
            "reg-names",
            id="swapped-register-names",
        ),
        pytest.param(
            MULTI_VM,
            "/delete-node/ &{/cpus/cpu@1}; &{/cpus/cpu@0} { reg = <0 1>; };",
            "one CPU ID",
            id="two-ids-one-cpu",
        ),
        pytest.param(
            MULTI_VM,
            "&gic { redistributor-stride = <0x40000>; };",
            "redistributor",
            id="redistributor-stride",
        ),
        pytest.param(
            MULTI_VM,
            "&gic { redistributor-regions = <2>; };",
            "redistributor",
            id="redistributor-regions",
        ),
        pytest.param(
            MULTI_VM,
            '&gic { reg-names = "gicr", "gicd"; };',
            "reg-names",
            id="unexpected-register-names",
        ),
        pytest.param(
            MULTI_VM,
            "&{/cpus/cpu@1} { timebase-frequency = <1000000>; };",
            "timebase-frequency",
            id="cpu-timebase",
        ),
        pytest.param(
            MULTI_VM,
            "&{/cpus/cpu@1} { /delete-property/ timebase-frequency; };"
            "&{/cpus} { timebase-frequency = <1000000>; };",
            "timebase-frequency",
            id="parent-timebase",
        ),
    ],
)
def test_guest_overlay_mismatch(tmp_path, app, changes, error):
    resources, edt, settings = example(tmp_path, app, changes)
    with pytest.raises(ValueError, match=error):
        validate.check_guest(edt, resources.vms[0], settings)


def test_guest_manual_cpu_start(tmp_path):
    resources, edt, settings = example(tmp_path, MULTI_VM)
    settings.pop("CONFIG_SMP")
    validate.check_guest(edt, resources.vms[0], settings)

    settings.pop("CONFIG_PM_CPU_OPS_PSCI")
    with pytest.raises(ValueError, match="CONFIG_PM_CPU_OPS_PSCI"):
        validate.check_guest(edt, resources.vms[0], settings)


def test_guest_inherits_timebase(tmp_path):
    resources, edt, settings = example(
        tmp_path,
        MULTI_VM,
        "&{/cpus/cpu@1} { /delete-property/ timebase-frequency; };"
        "&gic { redistributor-stride = <0x20000>; };",
    )
    validate.check_guest(edt, resources.vms[0], settings)


def test_explicit_binding_checks_each_vm(tmp_path):
    resources, edt, settings = example(
        tmp_path,
        MULTI_VM,
        host_changes="""
        &vm1 { zephyr,zvisor-virtual = <&vm1_gic &vm1_psci>; };
        /delete-node/ &vm1_timer;
        """,
    )
    path = tmp_path / "zvisor.json"
    zvisorlib.write_zvisor(resources, path)
    compiled = tmp_path / "edt.pickle"
    compiled.write_bytes(pickle.dumps(edt))
    (tmp_path / ".config").write_text("".join(f"{k}={v}\n" for k, v in settings.items()))
    elf = tmp_path / "guest.elf"
    info = tmp_path / "guest_info.h"
    binary = tmp_path / "guest.bin"
    write_elf(elf)
    write_info_header(elf, info)
    binary.write_bytes(IMAGE)
    source, build = host_project(
        tmp_path,
        f"""
        zvisor_add_image(TARGET app NAME guest INFO_HEADER "{info}" BIN "{binary}")
        zvisor_bind_vm(TARGET app VM_IDS 0 1 IMAGE guest GUEST_EDT "{compiled}")
        """,
        path,
    )
    configure(source, build)
    entries = Path("zephyr/zvisor/images/app")
    primary = build_target(build, entries / "vm0_entry.S", ok=False)
    assert "VM 1 Guest hardware differs from VM 0 at /timer" in messages(primary)
    peer = build_target(build, entries / "vm1_entry.S", ok=False)
    assert "VM 0 Guest hardware differs from VM 1 at /timer" in messages(peer)
