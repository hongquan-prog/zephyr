# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

include(${ZEPHYR_BASE}/cmake/modules/zvisor_sysbuild.cmake)

zvisor_sysbuild_watch_dts(
  INPUTS "${APP_DIR}/boards/qemu_cortex_a53_qemu_cortex_a53_smp_el2.overlay"
)

zvisor_sysbuild_add_guest(
  APPLICATION guest_rtc
  SOURCE_DIR ${APP_DIR}/guest_rtc
  BOARD zvisor_vm
  VM_IDS 0
)

zvisor_sysbuild_add_guest(
  APPLICATION guest_gpio
  SOURCE_DIR ${APP_DIR}/guest_gpio
  BOARD zvisor_vm
  VM_IDS 1
)
