.. SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:code-sample:: zvisor-passthrough-uart
   :name: ZVisor UART Passthrough
   :relevant-api: zvisor_apis

   Run an AArch64 EL1 Zephyr Guest under ZVisor with direct PL011 UART passthrough.

Overview
********

This sample starts a single-vCPU Zephyr Guest at AArch64 EL1 under a Zephyr
Host running ZVisor at EL2 on ``qemu_cortex_a53/qemu_cortex_a53/smp_el2``. The
Host disables its own ``uart0``, console, and shell, and assigns the physical
``arm,pl011`` UART to VM0 through ``zephyr,zvisor-passthrough``. The Guest owns the physical UART and
provides the interactive ``guest:~$`` shell.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/zvisor/passthrough/uart
   :board: qemu_cortex_a53/qemu_cortex_a53/smp_el2
   :gen-args: --sysbuild
   :goals: build

Run the built Host image in QEMU:

.. code-block:: console

   west build -d build/passthrough_uart -t run

Sample Output
*************

.. code-block:: console

   guest:~$ ZVisor Guest ready: 1 CPUs
   guest:~$ kernel uptime
   Uptime: 1234 ms
