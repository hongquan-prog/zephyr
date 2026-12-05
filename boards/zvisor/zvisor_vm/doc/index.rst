.. SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: zvisor_vm

Overview
********

The ``zvisor_vm`` board describes the ARM64 virtual machine that the
:ref:`ZVisor hypervisor <zvisor_hypervisor>` provides to a Guest. Zephyr runs on it in
Non-secure EL1. The board runs only as a ZVisor Guest: a ZVisor Host embeds the image, loads it
into VM RAM and starts the boot vCPU.

Hardware
********

The devicetree describes the emulated devices that ZVisor provides at fixed Guest physical
addresses:

.. list-table::
   :header-rows: 1

   * - Resource
     - Location
     - Description
   * - vCPU
     - ``cpu@0``
     - Cortex-A53 compatible boot vCPU
   * - RAM
     - ``0x40000000``
     - 2 MiB, selected by ``zephyr,sram``
   * - GICv3 distributor
     - ``0x08000000``
     - 64 KiB
   * - GICv3 redistributors
     - ``0x080a0000``
     - 128 KiB per vCPU
   * - PL011 UART (optional passthrough)
     - ``0x09000000``
     - Passthrough console and shell UART on SPI 1, 24 MHz clock, 115200 baud
   * - Architectural timer
     - PPIs 13, 14, 11 and 10
     - The Guest uses the virtual timer on PPI 11
   * - PSCI 0.2
     - HVC conduit
     - Starts secondary vCPUs through ``CPU_ON``

The Host owns the system counter. The ``timebase-frequency`` of the vCPUs must match the Host
counter frequency; the default of 62.5 MHz matches the QEMU ``virt`` platform.

Supported Features
==================

.. zephyr:board-supported-hw::

System Configuration
====================

The board configuration builds a Guest image with:

* Non-secure EL1 execution (:kconfig:option:`CONFIG_ARMV8_A_NS`), with the stage-1 MMU
  (:kconfig:option:`CONFIG_ARM_MMU`) and the FPU (:kconfig:option:`CONFIG_FPU`) disabled.
* :kconfig:option:`CONFIG_ARM64_SET_CNTFRQ_EL0` disabled, so the Guest never writes the counter
  frequency register.
* An image that runs from Guest RAM, without XIP or flash.
* A polled console on a passthrough PL011 UART when assigned, with the serial shell backend
  defaulting to polled mode when :kconfig:option:`CONFIG_SHELL` and
  :kconfig:option:`CONFIG_SHELL_BACKEND_SERIAL` are enabled.
* :kconfig:option:`CONFIG_PM_CPU_OPS` enabled by default with :kconfig:option:`CONFIG_SMP`, so
  secondary vCPUs start through PSCI.

Describe VM-specific hardware in the Guest application's ``boards/zvisor_vm.overlay`` and
set kernel options in ``prj.conf``. The board describes one vCPU. For an SMP Guest, add a
``cpu`` node for each
additional vCPU, extend the redistributor window by 128 KiB per vCPU, and set
:kconfig:option:`CONFIG_SMP` and :kconfig:option:`CONFIG_MP_MAX_NUM_CPUS`. The Guest devicetree
must match the VM definition in the Host devicetree.

Programming and Debugging
*************************

Building
========

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :host-os: unix
   :board: zvisor_vm
   :goals: build

The build produces :file:`zephyr.elf` and :file:`zephyr.bin`. The Host embeds the binary as the
payload of a VM and starts the boot vCPU at the ELF entry point.

Running Guests
==============

The board has no flash runner or emulator target. Run the image as the payload of a ZVisor Host;
:zephyr:code-sample:`zvisor-passthrough-uart`, :zephyr:code-sample:`zvisor-multi-vm`, and
:zephyr:code-sample:`zvisor-lifecycle` build a Host and its Zephyr Guests with Sysbuild.

References
**********

* :ref:`zvisor_hypervisor`
