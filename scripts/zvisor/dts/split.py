# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

from __future__ import annotations

import copy
from collections.abc import Iterable
from pathlib import Path

import extract
import zvisorlib
from devicetree import dtlib, edtlib


def _build_zvisor_validation_dt(dt: dtlib.DT, container_paths: tuple[str, ...]) -> dtlib.DT:
    zvisor_dt = copy.deepcopy(dt)
    for path in container_paths:
        container = zvisor_dt.get_node(path)
        status = container.props.get("status")
        enabled = status is None or (
            status.type == dtlib.Type.STRING and status.to_string() in ("okay", "ok")
        )
        for vm in container.nodes.values():
            roots = vm.nodes.values() if enabled else (vm,)
            for root in roots:
                for node in root.node_iter():
                    node.props = {
                        name: prop
                        for name, prop in node.props.items()
                        if (enabled and name == "status")
                        or name in ("phandle", "linux,phandle")
                        or name.startswith("#")
                    }

    return zvisor_dt


def _validate_zvisor_bindings(
    dt: dtlib.DT,
    containers: tuple[dtlib.Node, ...],
    bindings_dirs: Iterable[str | Path],
    *,
    warn_reg_unit_address_mismatch: bool = True,
    werror: bool = False,
    vendor_prefixes: dict[str, str] | None = None,
) -> None:
    container_paths = tuple(node.path for node in containers)
    dirs = [str(path) for path in bindings_dirs] or [str(zvisorlib.DEFAULT_BINDINGS_DIR)]
    try:
        zvisor_dt = _build_zvisor_validation_dt(dt, container_paths)
        zvisor_edt = edtlib.EDT(
            dt.initial_filename,
            dirs,
            warn_reg_unit_address_mismatch=warn_reg_unit_address_mismatch,
            default_prop_types=True,
            werror=werror,
            vendor_prefixes=vendor_prefixes,
            dt=zvisor_dt,
        )
    except (dtlib.DTError, edtlib.EDTError) as error:
        raise zvisorlib.ZvisorError(str(error)) from error

    for path in container_paths:
        container = zvisor_edt.get_node(path)
        if container.binding is None or container.binding.compatible != zvisorlib.ZVISOR_COMPAT:
            raise zvisorlib.ZvisorError(f"{path}: must match binding for {zvisorlib.ZVISOR_COMPAT}")
        if container.status == "okay":
            for child in container.children.values():
                if child.status != "okay":
                    continue
                if zvisorlib.VM_COMPAT not in child.compats:
                    continue
                if child.binding is None or child.binding.compatible != zvisorlib.VM_COMPAT:
                    raise zvisorlib.ZvisorError(
                        f"{child.path}: must match binding for {zvisorlib.VM_COMPAT}"
                    )


def split_dt(
    dt: dtlib.DT,
    bindings_dirs: Iterable[str | Path],
    unpruned_dts: Path | None = None,
    *,
    warn_reg_unit_address_mismatch: bool = True,
    werror: bool = False,
    vendor_prefixes: dict[str, str] | None = None,
) -> zvisorlib.ZvisorInput:
    containers = extract.find_zvisor_containers(dt.root)
    extract.validate_no_host_references_to_containers(dt, tuple(node.path for node in containers))
    _validate_zvisor_bindings(
        dt,
        containers,
        bindings_dirs,
        warn_reg_unit_address_mismatch=warn_reg_unit_address_mismatch,
        werror=werror,
        vendor_prefixes=vendor_prefixes,
    )
    vm_input = extract.extract_from_dt(dt, containers)
    if unpruned_dts is not None:
        zvisorlib.write_if_changed(unpruned_dts, str(dt) + "\n")
    for container in containers:
        dt.prune_node(container)
    return vm_input
