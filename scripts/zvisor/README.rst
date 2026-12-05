.. SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
.. SPDX-License-Identifier: Apache-2.0

ZVisor Devicetree Tooling
#########################

The Host devicetree is the single source of truth for ZVisor VM topology. The
tools in ``scripts/zvisor/`` validate the Host ``/zvisor`` subtree and resolve
its VM resources against the Host devicetree.

Layout and Pipeline
*******************

.. code-block:: text

   scripts/zvisor/dts/
   ├── split.py                            Pre-EDT split of zephyr,zvisor containers
   ├── zvisorlib.py                        Shared resource model, bindings, and atomic I/O
   ├── extract.py                          Host and VM resource extraction
   └── validate.py                         Host ownership checks

Zephyr's devicetree pipeline preprocesses the Host board DTS and overlays,
parses the merged tree once with ``dtlib``, and invokes ``split.py`` inside
``gen_edt.py`` whenever a ``zephyr,zvisor`` node is present. ``split.py``
validates the container and VM bindings, keeps the VM declarations in memory,
saves the unpruned tree in ``zvisor/zephyr.zvisor.dts`` for Sysbuild variants,
and removes the containers. ``gen_edt.py`` resolves the declarations against the
remaining Host EDT and writes ``zvisor/zvisor.json`` before Kconfig runs.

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
