.. SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
.. SPDX-License-Identifier: Apache-2.0

ZVisor Devicetree Tooling
#########################

The Host devicetree is the single source of truth for ZVisor VM topology. The
tools in ``scripts/zvisor/`` validate the Host ``/zvisor`` subtree, generate
static Host VM definitions, and check Zephyr Guest builds against their assigned resources.

Layout and Pipeline
*******************

.. code-block:: text

   scripts/zvisor/dts/
   ├── split.py                            Pre-EDT split of zephyr,zvisor containers
   ├── gen_defines.py                      Host zvisor_generated.h and zvisor_vms.inc
   ├── zvisorlib.py                        Shared resource model, bindings, and atomic I/O
   ├── extract.py                          Host and VM resource extraction
   └── validate.py                         Host ownership and built Guest EDT/Kconfig checks

The build pipeline runs in three stages:

#. Zephyr's devicetree pipeline preprocesses the Host board DTS and overlays,
   parses the merged tree once with ``dtlib``, and invokes ``split.py`` inside
   ``gen_edt.py`` whenever a ``zephyr,zvisor`` node is present. ``split.py``
   validates the container and VM bindings, keeps the VM declarations in memory,
   saves the unpruned tree in ``zvisor/zephyr.zvisor.dts`` for Sysbuild variants,
   and removes the containers. ``gen_edt.py`` resolves the declarations against the
   remaining Host EDT and writes ``zvisor/zvisor.json`` before Kconfig runs.
#. ``gen_defines.py`` reads only ``zvisor.json`` and emits sizing macros in
   ``zvisor_generated.h`` and VM descriptors in ``zvisor_vms.inc``.
#. A Zephyr Guest builds with the ``zvisor_vm`` board DTS. Put hardware differences in the
   application's ``boards/zvisor_vm.overlay``, driver bindings in ``dts/bindings``, and
   configuration settings in ``prj.conf``. ``validate.py`` checks its compiled EDT and
   Kconfig against its VM in ``zvisor.json``.

DTS Input Rules
***************

Within the enabled ``zephyr,zvisor`` node (``#address-cells = <1>``,
``#size-cells = <0>``), each ``zephyr,zvisor-vm`` node uses a unique numeric
``reg`` as its VM identifier (``vm@<id>``). Because ``zephyr,zvisor``
containers are split out before Host EDT evaluation, Guest hardware nodes inside
the VM use native Zephyr compatibles, bindings, and standard Devicetree
``status`` semantics (omitted or ``"okay"`` for enabled nodes, ``"disabled"``
or ``"reserved"`` for inactive nodes) without leaking into the Host build.
Mapping properties on the VM node bind them:

* **vCPUs** (``zephyr,zvisor-vcpus`` / ``zephyr,zvisor-boot-cpu``): native CPU
  nodes (``reg``, ``device_type = "cpu"``, ``timebase-frequency``) paired as
  ``<&guest_cpu &host_cpu>`` in ``zephyr,zvisor-vcpus``. Each physical CPU may
  be assigned to at most one vCPU. ``zephyr,zvisor-boot-cpu`` selects the boot
  vCPU ``reg`` value (defaults to ``0``).
* **Memory** (``zephyr,zvisor-memory``): native ``mmio-sram`` /
  ``device_type = "memory"`` nodes paired as ``<&guest_mem &host_resmem>`` in
  ``zephyr,zvisor-memory``, referencing a Host ``reserved-memory`` node outside
  Zephyr's managed SRAM. ``config/zephyr,sram`` selects private boot RAM;
  non-boot windows may be shared across VMs.
* **Virtual devices** (``zephyr,zvisor-virtual``): native Guest virtual
  devices listed in ``zephyr,zvisor-virtual`` (such as
  ``"arm,gic-v3", "arm,gic"`` with a 64 KiB distributor and 128 KiB per-vCPU
  redistributor, ``"arm,armv8-timer"``, or ``"arm,psci-0.2"``).
* **Passthrough devices** (``zephyr,zvisor-passthrough``): native Guest
  peripheral nodes paired with disabled Host peripherals as
  ``<&guest_dev &host_dev>`` in ``zephyr,zvisor-passthrough``. Host peripherals
  with ``dmas``, ``dma-ranges``, or ``iommus`` are rejected. Declare Guest clocks
  and their references in the Guest devicetree.
  Register windows must be page-aligned with matching sizes; interrupts must be
  a single level SPI with ``vINTID == pINTID``.
* **Guest UART**: a passthrough ``arm,pl011`` or ``ns16550`` device selected by
  ``config/zephyr,console`` and ``config/zephyr,shell-uart``.

Use symbolic node labels rather than literal phandles. Labels are global in the
Host DTS; use distinct labels per VM. Cross-VM references are rejected.

Standalone Checks
*****************

To check a separately built Guest:

.. code-block:: console

   python scripts/zvisor/dts/validate.py \
     --zvisor build/host/zephyr/zvisor/zvisor.json --vm-id 0 \
     --edt-pickle build/guest/zephyr/edt.pickle --config build/guest/zephyr/.config

The checker compares vCPU IDs and timebases, named register windows, boot RAM, device
compatibles, GIC redistributor layout and interrupt routing. It checks ``CONFIG_SMP`` and
``CONFIG_MP_MAX_NUM_CPUS`` against the vCPU count and requires ``CONFIG_NUM_IRQS`` to cover
the highest assigned virtual interrupt ID.
Pass ``--shared-vm-id`` for each additional VM using the same image to validate the shared
Guest hardware description, memory permissions and boot vCPU.
