# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "scripts/zvisor/dts"))
sys.path.insert(0, str(REPO / "scripts/dts/python-devicetree/src"))

import test_zvisorlib  # noqa: E402
import validate  # noqa: E402
from devicetree import edtlib  # noqa: E402


def guest_dts():
    return (
        "/dts-v1/;\n"
        "/ {\n"
        "    #address-cells = <1>;\n"
        "    #size-cells = <1>;\n"
        '    compatible = "zephyr,zvisor-vm-guest";\n'
        "    chosen { zephyr,sram = &ram; };\n"
        "    cpus {\n"
        "        #address-cells = <1>;\n"
        "        #size-cells = <0>;\n"
        "        timebase-frequency = <62500000>;\n"
        '        cpu@0 { compatible = "arm,cortex-a53"; device_type = "cpu"; reg = <0>; };\n'
        "    };\n"
        "    gic: interrupt-controller@8000000 {\n"
        '        compatible = "arm,gic-v3", "arm,gic";\n'
        "        reg = <0x8000000 0x10000>, <0x80a0000 0x20000>;\n"
        "        interrupt-controller;\n"
        "        #interrupt-cells = <4>;\n"
        "    };\n"
        "    timer {\n"
        '        compatible = "arm,armv8-timer";\n'
        "        interrupt-parent = <&gic>;\n"
        "        interrupts = <1 13 2 160>, <1 14 2 160>, <1 11 2 160>, <1 10 2 160>;\n"
        "    };\n"
        '    ram: memory@40000000 { compatible = "mmio-sram"; reg = <0x40000000 0x200000>; };\n'
        "};\n"
    )


@pytest.mark.parametrize(
    ("before", "after", "config", "error"),
    [
        ("<1 13 2 160>", "<1 13 2 128>", {}, None),
        ("<1 13 2 160>", "<1 12 2 160>", {}, "interrupts differ"),
        ("reg = <0>;", "reg = <1>;", {}, "CPUs"),
        ("", "", {"CONFIG_SMP": "y"}, "CONFIG_SMP"),
        ("", "", {"CONFIG_MP_MAX_NUM_CPUS": "2"}, "CONFIG_MP_MAX_NUM_CPUS"),
        ("", "", {"CONFIG_NUM_IRQS": "30"}, "CONFIG_NUM_IRQS"),
        ("", "", {"CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC": "1000000"}, "SYS_CLOCK_HW_CYCLES_PER_SEC"),
        ("", "", {"CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC": "62500000"}, None),
    ],
)
def test_guest_resources(tmp_path, before, after, config, error):
    resources = test_zvisorlib.resolve(tmp_path, test_zvisorlib.arm_timer_source())
    source = tmp_path / "zephyr.dts"
    source.write_text(guest_dts().replace(before, after), encoding="utf-8")
    edt = edtlib.EDT(str(source), [str(REPO / "dts/bindings")])
    settings = {"CONFIG_MP_MAX_NUM_CPUS": "1", "CONFIG_NUM_IRQS": "31", **config}
    if error:
        with pytest.raises(ValueError, match=error):
            validate.check_guest(edt, resources.vms[0], settings)
    else:
        validate.check_guest(edt, resources.vms[0], settings)


def test_guest_passthrough_high_spi_and_irq_type_mismatch(tmp_path):
    resources = test_zvisorlib.resolve(
        tmp_path,
        test_zvisorlib.passthrough_source(200, 200),
    )
    vm = resources.vms[0]

    def make_edt(name: str, irq_spec: str) -> edtlib.EDT:
        dts = tmp_path / f"{name}.dts"
        dts.write_text(
            guest_dts().replace(
                "    ram: memory@40000000",
                "    uartclk: apb-pclk {\n"
                '        compatible = "fixed-clock";\n'
                "        #clock-cells = <0>;\n"
                "        clock-frequency = <24000000>;\n"
                "    };\n"
                "    serial@a000000 {\n"
                '        compatible = "arm,pl011";\n'
                "        reg = <0xa000000 0x1000>;\n"
                "        interrupt-parent = <&gic>;\n"
                f"        interrupts = {irq_spec};\n"
                "        clocks = <&uartclk>;\n"
                "    };\n"
                "    ram: memory@40000000",
            ),
            encoding="utf-8",
        )
        return edtlib.EDT(str(dts), [str(REPO / "dts/bindings")])

    valid_edt = make_edt("valid", "<0 200 2 160>")
    validate.check_guest(valid_edt, vm, {"CONFIG_MP_MAX_NUM_CPUS": "1", "CONFIG_NUM_IRQS": "233"})
    with pytest.raises(ValueError, match="Guest XIP is not supported"):
        validate.check_guest(
            valid_edt,
            vm,
            {"CONFIG_MP_MAX_NUM_CPUS": "1", "CONFIG_NUM_IRQS": "233", "CONFIG_XIP": "y"},
        )
    with pytest.raises(ValueError, match="CONFIG_NUM_IRQS must be at least 233"):
        validate.check_guest(
            valid_edt, vm, {"CONFIG_MP_MAX_NUM_CPUS": "1", "CONFIG_NUM_IRQS": "232"}
        )

    wrong_type_edt = make_edt("wrong_type", "<1 216 2 160>")
    with pytest.raises(ValueError, match="interrupts differ"):
        validate.check_guest(
            wrong_type_edt,
            vm,
            {"CONFIG_MP_MAX_NUM_CPUS": "1", "CONFIG_NUM_IRQS": "233"},
        )


def test_guest_local_sw_devices_and_non_cpu_regs(tmp_path):
    resources = test_zvisorlib.resolve(tmp_path, test_zvisorlib.arm_timer_source())
    vm = resources.vms[0]
    settings = {"CONFIG_MP_MAX_NUM_CPUS": "1", "CONFIG_NUM_IRQS": "31"}

    def check(name: str, extra_nodes: str) -> None:
        dts = tmp_path / f"{name}.dts"
        dts.write_text(
            guest_dts().replace(
                "    ram: memory@40000000", extra_nodes + "    ram: memory@40000000"
            ),
            encoding="utf-8",
        )
        edt = edtlib.EDT(str(dts), [str(REPO / "dts/bindings")])
        validate.check_guest(edt, vm, settings)

    # Pure in-Guest software UART without CPU MMIO regs or interrupts is allowed.
    check(
        "uart_emul",
        "    uart-emul0 {\n"
        '        compatible = "zephyr,uart-emul";\n'
        "        current-speed = <0>;\n"
        "        status = \"okay\";\n"
        "    };\n",
    )

    # Local address space regs under a container without `ranges` are allowed.
    check(
        "sim_flash",
        "    flash-controller {\n"
        '        compatible = "zephyr,sim-flash";\n'
        "        #address-cells = <1>;\n"
        "        #size-cells = <1>;\n"
        "        erase-value = <0xff>;\n"
        "        flash@0 {\n"
        '            compatible = "soc-nv-flash";\n'
        "            reg = <0x0 0x40000>;\n"
        "            erase-block-size = <4096>;\n"
        "            write-block-size = <1>;\n"
        "            partitions {\n"
        '                compatible = "fixed-partitions";\n'
        "                #address-cells = <1>;\n"
        "                #size-cells = <1>;\n"
        "                partition@0 {\n"
        '                    label = "storage";\n'
        "                    reg = <0x0 0x40000>;\n"
        "                };\n"
        "            };\n"
        "        };\n"
        "    };\n",
    )

    # Unassigned CPU-addressable MMIO device (even without interrupts) is rejected.
    with pytest.raises(ValueError, match="Guest registers differ at /soc/serial@9000000"):
        check(
            "unassigned_mmio_uart",
            "    uartclk: apb-pclk {\n"
            '        compatible = "fixed-clock";\n'
            "        #clock-cells = <0>;\n"
            "        clock-frequency = <24000000>;\n"
            "    };\n"
            "    soc {\n"
            "        ranges;\n"
            "        #address-cells = <1>;\n"
            "        #size-cells = <1>;\n"
            "        serial@9000000 {\n"
            '            compatible = "arm,pl011";\n'
            "            reg = <0x9000000 0x1000>;\n"
            "            clocks = <&uartclk>;\n"
            "        };\n"
            "    };\n",
        )

    # Any unassigned node claiming an interrupt is rejected.
    with pytest.raises(ValueError, match="unassigned Guest device /fake-irq"):
        check(
            "unassigned_irq",
            "    fake-irq {\n"
            '        compatible = "zephyr,uart-emul";\n'
            "        current-speed = <0>;\n"
            "        interrupt-parent = <&gic>;\n"
            "        interrupts = <0 1 4 160>;\n"
            "    };\n",
        )
