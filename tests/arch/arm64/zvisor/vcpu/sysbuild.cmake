# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

include(${ZEPHYR_BASE}/cmake/modules/zvisor_sysbuild.cmake)

ExternalZephyrProject_Add(
  APPLICATION zvisor_guest
  SOURCE_DIR ${APP_DIR}/guest
  BOARD qemu_cortex_a53
  BUILD_ONLY TRUE
)
zvisor_sysbuild_export_payload(APPLICATION zvisor_guest)

ExternalProject_Get_Property(zvisor_guest BINARY_DIR)
set(${DEFAULT_IMAGE}_ZVISOR_TEST_GUEST_DIR "${BINARY_DIR}/zephyr" CACHE INTERNAL
    "Directory of the exported ZVisor Guest payload"
)
