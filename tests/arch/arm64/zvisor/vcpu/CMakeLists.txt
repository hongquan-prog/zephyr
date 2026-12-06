# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(arm64_vcpu)

if(CONFIG_ZVISOR_ARM64)
  if(NOT SYSBUILD)
    message(FATAL_ERROR
      "arm64_vcpu embeds a Zephyr Guest and must be built with Sysbuild"
    )
  endif()

  zephyr_get(ZVISOR_TEST_GUEST_DIR SYSBUILD LOCAL)
  if("${ZVISOR_TEST_GUEST_DIR}" STREQUAL "")
    message(FATAL_ERROR "Missing Sysbuild Guest payload directory")
  endif()
  set(guest_info "${ZVISOR_TEST_GUEST_DIR}/include/public/zephyr_image_info.h")
  set(guest_bin "${ZVISOR_TEST_GUEST_DIR}/zvisor_payload.bin")
  set(prefix zvisor_payload_zephyr_guest)

  include(${ZEPHYR_BASE}/cmake/modules/zvisor.cmake)
  zvisor_embed_image(TARGET app BIN "${guest_bin}" SYMBOLS ${prefix} ALIGNMENT 16)

  # The Guest boots from the RAM window in guest_layout.h, not from a Host VM
  # description, so check the payload against that contract.
  set(guest_layout "${CMAKE_CURRENT_SOURCE_DIR}/guest/guest_layout.h")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${guest_layout}")
  file(STRINGS "${guest_layout}" guest_layout_lines
    REGEX "^#define ZVISOR_TEST_GUEST_RAM_(GPA|SIZE)[ \t]+UINT64_C\\(0x[0-9a-fA-F]+\\)"
  )
  foreach(line IN LISTS guest_layout_lines)
    if(line MATCHES "ZVISOR_TEST_GUEST_RAM_(GPA|SIZE)[ \t]+UINT64_C\\((0x[0-9a-fA-F]+)\\)")
      set(guest_ram_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
    endif()
  endforeach()
  if(NOT DEFINED guest_ram_GPA OR NOT DEFINED guest_ram_SIZE)
    message(FATAL_ERROR "guest_layout.h must define the Guest RAM contract")
  endif()

  set(entry_script "${ZEPHYR_BASE}/cmake/modules/zvisor_gen_entry.cmake")
  set(guest_entry "${ZEPHYR_BINARY_DIR}/zvisor/zephyr_guest_entry.S")
  add_custom_command(
    OUTPUT "${guest_entry}"
    COMMAND "${CMAKE_COMMAND}"
            "-DBOOT_GPA=${guest_ram_GPA}"
            "-DBOOT_SIZE=${guest_ram_SIZE}"
            "-DSYMBOL_PREFIX=${prefix}"
            "-DINFO_HEADER=${guest_info}"
            "-DBIN=${guest_bin}"
            "-DOUTPUT=${guest_entry}"
            -P "${entry_script}"
    DEPENDS "${guest_info}" "${guest_bin}" "${entry_script}"
    COMMENT "Checking the ZVisor Guest payload against guest_layout.h"
    VERBATIM
  )
  target_sources(app PRIVATE "${guest_entry}")
endif()

target_sources(app PRIVATE src/main.c src/guest.S)
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/guest)
target_include_directories(app PRIVATE
  ${ZEPHYR_BASE}/arch/arm64/core
)
