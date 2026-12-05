.. SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:code-sample:: zvisor-passthrough-multi-device
   :name: ZVisor Multi-VM Multi-Device Passthrough
   :relevant-api: zvisor_apis

   Assign distinct physical peripherals to two heterogeneous Zephyr Guests under one Host.

Overview
********

This sample builds two distinct Zephyr Guest images with Sysbuild and assigns a
separate physical peripheral to each VM while the Host retains ``uart0``:

* ``vm0`` owns the physical ``arm,pl031`` RTC (``0x09010000``, ``SPI 2``) and
  receives a 1-second hardware alarm interrupt.
* ``vm1`` owns the physical ``arm,pl061`` GPIO controller (``0x09030000``,
  ``SPI 7``) and exercises output register access.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/zvisor/passthrough/multi_device
   :board: qemu_cortex_a53/qemu_cortex_a53/smp_el2
   :gen-args: --sysbuild
   :goals: build

Run the built Host image in QEMU:

.. code-block:: console

   west build -d build/passthrough_multi_device -t run

Sample Output
*************

.. code-block:: console

   vm0 PL031 RTC ready: pid=0x00141031 irqs=1
   vm1 PL061 GPIO ready: pid=0x00041061 value=0x05
   Multi-device passthrough complete: 2 VMs
