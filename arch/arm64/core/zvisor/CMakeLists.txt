# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_include_directories(${ZEPHYR_BASE}/arch/arm64/core)

zephyr_library_sources_ifdef(CONFIG_ARM64_STAGE2 stage2.c)
zephyr_library_sources_ifdef(CONFIG_ARM64_VTIMER vtimer.c)

if(CONFIG_ARM64_VCPU)
  zephyr_constants_library(
    NAME arm64_vcpu_context_offsets
    SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/offsets.c
    INCLUDES ${ZEPHYR_BASE}/arch/common/include
    DEPENDS heap_constants
  )
  zephyr_library_sources(switch.c switch.S sysreg.c)
endif()

if(CONFIG_ZVISOR_ARM64)
  zephyr_library_sources(arm64.c virq.c trap.c mmio.c psci.c)
endif()
