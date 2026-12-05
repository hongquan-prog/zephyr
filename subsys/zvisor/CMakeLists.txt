# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

zephyr_library()

zephyr_library_include_directories(
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_BINARY_DIR}"
)

set(zvisor_generator "${ZEPHYR_BASE}/scripts/zvisor/dts/gen_defines.py")
set(zvisor_json "${ZEPHYR_BINARY_DIR}/zvisor/zvisor.json")
set(zvisor_header "${ZEPHYR_BINARY_DIR}/include/generated/zephyr/zvisor_generated.h")
set(zvisor_vms_inc "${CMAKE_CURRENT_BINARY_DIR}/zvisor_vms.inc")
set(zvisor_args)
if(EXISTS "${zvisor_json}")
  list(APPEND zvisor_args --zvisor "${zvisor_json}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${zvisor_json}")
endif()

execute_process(
  COMMAND ${PYTHON_EXECUTABLE} "${zvisor_generator}"
    ${zvisor_args}
    --header-out "${zvisor_header}"
    --vms-out "${zvisor_vms_inc}"
  COMMAND_ERROR_IS_FATAL ANY
)

zephyr_library_sources(
    cpu.c
    vaddr.c
    payload.c
    vcpu.c
    vcpu_thread.c
    vdev.c
    vm.c
    vm_dt.c
    zvisor.c
)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${zvisor_generator}"
  "${ZEPHYR_BASE}/scripts/zvisor/dts/zvisorlib.py"
)

add_subdirectory_ifdef(CONFIG_ZVISOR_IVSHMEM_FLAT ivshmem)
add_subdirectory_ifdef(CONFIG_ZVISOR_SHELL shell)
