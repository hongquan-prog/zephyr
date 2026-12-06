# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

# Copy a Sysbuild Guest image's current kernel BIN artifact to the
# deterministic zvisor_payload.bin path and verify zephyr_image_info.h after the
# Guest builds.

if("${BINARY_DIR}" STREQUAL "" OR "${IMAGE}" STREQUAL "")
  message(FATAL_ERROR "zvisor_export_payload.cmake requires BINARY_DIR and IMAGE")
endif()

set(cache_file "${BINARY_DIR}/CMakeCache.txt")
if(NOT EXISTS "${cache_file}")
  message(FATAL_ERROR "Sysbuild image ${IMAGE} cache is missing: ${cache_file}")
endif()

file(STRINGS "${cache_file}" matches REGEX "^BYPRODUCT_KERNEL_BIN_NAME:[^=]*=" ENCODING UTF-8)
if("${matches}" STREQUAL "")
  message(FATAL_ERROR "Sysbuild image ${IMAGE} produces no kernel BIN")
endif()
list(GET matches -1 line)
string(REGEX REPLACE "^BYPRODUCT_KERNEL_BIN_NAME:[^=]*=" "" artifact "${line}")
if("${artifact}" STREQUAL "" OR NOT EXISTS "${artifact}")
  message(FATAL_ERROR "Sysbuild image ${IMAGE} kernel BIN is missing: ${artifact}")
endif()
set(output "${BINARY_DIR}/zephyr/zvisor_payload.bin")
if(NOT "${artifact}" STREQUAL "${output}")
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${artifact}" "${output}"
    COMMAND_ERROR_IS_FATAL ANY
  )
endif()

set(info_header "${BINARY_DIR}/zephyr/include/public/zephyr_image_info.h")
if(NOT EXISTS "${info_header}")
  message(FATAL_ERROR "Sysbuild image ${IMAGE} image info header is missing: ${info_header}")
endif()
