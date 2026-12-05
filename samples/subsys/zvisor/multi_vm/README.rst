.. SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:code-sample:: zvisor-multi-vm
   :name: ZVisor Multi-VM All-CPU Assignment
   :relevant-api: zvisor_apis

   Run two dual-vCPU AArch64 EL1 Zephyr Guests on all four CPUs.

Overview
********

This sample assigns all four physical CPUs to two Zephyr Guests. VM0 uses
CPU0 and CPU1, and VM1 uses CPU2 and CPU3. The Host shell is disabled.
Sysbuild compiles one
``zvisor_vm`` Guest image and binds it to both VMs via
``zvisor_sysbuild_add_guest(... VM_IDS 0 1)``. Each Guest verifies both of its
vCPUs and publishes a counter for each in shared RAM. The main thread maps
the status pages, arms a bounded boot check and returns. The timer callback
checks both counters and each VM's running and fault state before reporting
success. It stops polling after success, failure or timeout.

The default configuration assigns every CPU to a Guest. The manual startup
scenario creates and starts both VMs in ``main()`` before returning.
Two more Twister scenarios leave CPU1 or CPUs 1 and 4 for Host threads.
All four assign CPU0 to VM0.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/zvisor/multi_vm
   :board: qemu_cortex_a53/qemu_cortex_a53/smp_el2
   :west-args: --sysbuild
   :build-dir: multi_vm
   :goals: build

Run the built Host image in QEMU:

.. code-block:: console

   west build -d build/multi_vm -t run

Sample Output
*************

.. code-block:: console

   Host CPU mask: 0x0
   VM0: ZVisor Guest ready: 2 CPUs
   VM1: ZVisor Guest ready: 2 CPUs
   ZVisor SMP sample ready: 2 VMs, 4 vCPUs
