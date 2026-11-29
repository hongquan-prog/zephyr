# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

include(${ZEPHYR_BASE}/cmake/modules/zvisor_sysbuild.cmake)

zvisor_sysbuild_watch_dts(
  INPUTS "${APP_DIR}/boards/qemu_cortex_a53_qemu_cortex_a53_smp_el2.overlay"
)

zvisor_sysbuild_add_guest(
  APPLICATION zvisor_guest_vm0
  SOURCE_DIR ${APP_DIR}/guest
  BOARD zvisor_vm
  VM_IDS 0
  CONF_FILES "${APP_DIR}/guest/initiator.conf"
)

zvisor_sysbuild_add_guest(
  APPLICATION zvisor_guest_vm1
  SOURCE_DIR ${APP_DIR}/guest
  BOARD zvisor_vm
  VM_IDS 1
  CONF_FILES "${APP_DIR}/guest/responder.conf"
  OVERLAY_FILES "${APP_DIR}/guest/responder.overlay"
)
