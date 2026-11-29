.. SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:code-sample:: zvisor-lifecycle
   :name: ZVisor Programmatic VM Lifecycle
   :relevant-api: zvisor_apis

   Manage two ZVisor VMs from Host application code with custom startup rollback
   and lifecycle control.

Overview
********

This sample disables :kconfig:option:`CONFIG_ZVISOR_AUTO_START` and controls two
Zephyr Guests directly through :zephyr_file:`include/zephyr/zvisor/zvisor.h`:

* Discovers all statically declared VMs in ``ZVISOR_VM_DEFINED``.
* Starts all VMs under an all-or-nothing policy, destroying previously created
  VMs if any VM fails to create or start.
* Verifies Guest execution, then exercises stop, reset, restart, and destroy
  transitions on ``vm0``.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/zvisor/lifecycle
   :board: qemu_cortex_a53/qemu_cortex_a53/smp_el2
   :gen-args: --sysbuild
   :goals: build

Run the built Host image in QEMU:

.. code-block:: console

   west build -d build/lifecycle -t run

Sample Output
*************

.. code-block:: console

   Discovered 2 DEFINED VMs
   vm0: running (heartbeat 3)
   vm1: running (heartbeat 3)
   vm0: stopped
   vm0: reset to READY
   vm0: restarted (heartbeat 1)
   ZVisor lifecycle sample complete: 2 VMs
