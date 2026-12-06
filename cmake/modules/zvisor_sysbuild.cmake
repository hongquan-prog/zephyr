# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

# Sysbuild API for ZVisor Guest images, for use in sysbuild.cmake.
#
# zvisor_sysbuild_add_guest() builds an unmodified Zephyr application as the
# Guest of one or more Host VMs; zvisor_bind_sysbuild_guests() in the Host
# application embeds it.

include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/zvisor.cmake")

if(NOT DEFINED DEFAULT_IMAGE)
  message(FATAL_ERROR "zvisor_sysbuild.cmake must be included from a Sysbuild sysbuild.cmake")
endif()

# Restore ZVisor-managed cache entries from the previous configure before
# clearing the Guest list so removed Guests leave no stale overrides behind.
set(_zvisor_prev_guests "$CACHE{ZVISOR_SYSBUILD_MANAGED_GUESTS}")
foreach(_zvisor_prev IN LISTS _zvisor_prev_guests)
  set(_zvisor_var "${_zvisor_prev}_DTS_SOURCE")
  if(DEFINED CACHE{${_zvisor_var}_ZVISOR_SET})
    if("$CACHE{${_zvisor_var}}" STREQUAL "$CACHE{${_zvisor_var}_ZVISOR_SET}")
      unset(${_zvisor_var} CACHE)
    endif()
    unset(${_zvisor_var}_ZVISOR_SET CACHE)
  endif()
  foreach(_zvisor_var ${_zvisor_prev}_EXTRA_CONF_FILE ${_zvisor_prev}_EXTRA_DTC_OVERLAY_FILE)
    if(DEFINED CACHE{${_zvisor_var}} AND
       "$CACHE{${_zvisor_var}}" STREQUAL "$CACHE{${_zvisor_var}_ZVISOR_COMPOSED}")
      set(_zvisor_user "$CACHE{${_zvisor_var}_ZVISOR_USER}")
      if("${_zvisor_user}" STREQUAL "")
        unset(${_zvisor_var} CACHE)
      else()
        set(${_zvisor_var} "${_zvisor_user}" CACHE STRING "" FORCE)
      endif()
    endif()
  endforeach()
endforeach()
unset(_zvisor_prev_guests)
unset(_zvisor_prev)
unset(_zvisor_var)
unset(_zvisor_user)
set(ZVISOR_SYSBUILD_MANAGED_GUESTS "" CACHE INTERNAL "ZVisor-managed Sysbuild Guests")

# Sysbuild configures the Host inside find_package(Sysbuild), right after the
# last sysbuild.cmake, so every registration publishes the Guest list at once.
# The list restarts empty on each configure, also when no Guest remains.
set(${DEFAULT_IMAGE}_ZVISOR_SYSBUILD_GUESTS "" CACHE INTERNAL "ZVisor Sysbuild Guests")

# Keep application files ahead of user files across reconfigures. A cache value
# equal to the last composition is unchanged; any other value, including an
# unset one, is the new user value.
function(_zvisor_compose_guest_files variable)
  set(user "$CACHE{${variable}}")
  if(DEFINED CACHE{${variable}} AND
     "${user}" STREQUAL "$CACHE{${variable}_ZVISOR_COMPOSED}")
    set(user "$CACHE{${variable}_ZVISOR_USER}")
  endif()
  set(files ${ARGN} ${user})
  set(${variable}_ZVISOR_USER "${user}" CACHE INTERNAL "User part of ${variable}")
  set(${variable}_ZVISOR_COMPOSED "${files}" CACHE INTERNAL "Composed ${variable}")
  set(${variable} "${files}" CACHE STRING "ZVisor Guest files followed by user files" FORCE)
endfunction()

function(_zvisor_watch_dts_depfile depfile app_dir)
  if(EXISTS "${depfile}")
    toolchain_parse_make_rule("${depfile}" includes)
    set(paths)
    foreach(path IN LISTS includes)
      cmake_path(ABSOLUTE_PATH path BASE_DIRECTORY "${app_dir}" NORMALIZE)
      list(APPEND paths "${path}")
    endforeach()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${paths})
  endif()
  get_filename_component(dep_dir "${depfile}" DIRECTORY)
  set(dtlib_includes "${dep_dir}/zephyr.dts.includes")
  if(EXISTS "${dtlib_includes}")
    file(STRINGS "${dtlib_includes}" native_includes)
    if(native_includes)
      set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${native_includes})
    endif()
  endif()
endfunction()

# Usage:
#   zvisor_sysbuild_watch_dts([INPUTS <file>...])
#
# Reconfigure Sysbuild when a Host
# devicetree input changes: INPUTS, the Host overlays, every file the Host
# devicetree includes, and the ZVisor devicetree scripts and bindings.
# zvisor_sysbuild_add_guest() calls it.
function(zvisor_sysbuild_watch_dts)
  cmake_parse_arguments(PARSE_ARGV 0 arg "" "" "INPUTS")
  _zvisor_check_arguments(zvisor_sysbuild_watch_dts)
  set(inputs)
  foreach(input IN LISTS arg_INPUTS)
    cmake_path(ABSOLUTE_PATH input BASE_DIRECTORY "${APP_DIR}" NORMALIZE)
    list(APPEND inputs "${input}")
  endforeach()
  foreach(var DTC_OVERLAY_FILE EXTRA_DTC_OVERLAY_FILE)
    if(DEFINED ${DEFAULT_IMAGE}_${var})
      set(overlays "${${DEFAULT_IMAGE}_${var}}")
    else()
      set(overlays "${${var}}")
    endif()
    zephyr_list(TRANSFORM overlays NORMALIZE_PATHS)
    foreach(overlay IN LISTS overlays)
      cmake_path(ABSOLUTE_PATH overlay BASE_DIRECTORY "${APP_DIR}" NORMALIZE)
      list(APPEND inputs "${overlay}")
    endforeach()
  endforeach()
  list(APPEND inputs "${ZEPHYR_BASE}/scripts/dts/gen_edt.py")
  foreach(script split extract validate zvisorlib)
    list(APPEND inputs "${ZEPHYR_BASE}/scripts/zvisor/dts/${script}.py")
  endforeach()
  file(GLOB bindings CONFIGURE_DEPENDS "${ZEPHYR_BASE}/dts/bindings/zvisor/*.yaml")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${inputs} ${bindings})

  get_property(scheduled GLOBAL PROPERTY ZVISOR_SYSBUILD_WATCH_SCHEDULED)
  if(NOT scheduled)
    set_property(GLOBAL PROPERTY ZVISOR_SYSBUILD_WATCH_SCHEDULED TRUE)
    # The Host writes the include list of its devicetree while it is configured.
    set(depfile "${CMAKE_BINARY_DIR}/${DEFAULT_IMAGE}/zephyr/zephyr.dts.d")
    cmake_language(EVAL CODE
      "cmake_language(DEFER DIRECTORY [[${CMAKE_SOURCE_DIR}]]
                      CALL _zvisor_watch_dts_depfile [[${depfile}]] [[${APP_DIR}]])"
    )
  endif()
endfunction()

function(_zvisor_export_payload image host)
  ExternalProject_Get_Property("${image}" BINARY_DIR)
  unset(artifact)
  sysbuild_get(artifact IMAGE "${image}" VAR BYPRODUCT_KERNEL_BIN_NAME CACHE)
  if("${artifact}" STREQUAL "")
    message(FATAL_ERROR "Sysbuild image ${image} produces no kernel BIN")
  endif()
  set(outputs
    "${BINARY_DIR}/zephyr/zvisor_payload.bin"
    "${BINARY_DIR}/zephyr/include/public/zephyr_image_info.h"
  )
  # Resolve BYPRODUCT_KERNEL_BIN_NAME at build time so incremental changes
  # to CONFIG_KERNEL_BIN_NAME inside the Guest never embed stale artifacts.
  add_custom_target("${image}_zvisor_payload"
    COMMAND "${CMAKE_COMMAND}"
            "-DBINARY_DIR=${BINARY_DIR}"
            "-DIMAGE=${image}"
            -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/zvisor_export_payload.cmake"
    BYPRODUCTS ${outputs}
    COMMENT "Exporting ZVisor payload of ${image}"
    VERBATIM
  )
  add_dependencies("${image}_zvisor_payload" "${image}")
  add_dependencies("${host}" "${image}_zvisor_payload")
endfunction()

# Usage:
#   zvisor_sysbuild_export_payload(APPLICATION <name>)
#
# Build Sysbuild image <name> with CONFIG_BUILD_OUTPUT_BIN=y and
# CONFIG_BUILD_OUTPUT_INFO_HEADER=y before ${DEFAULT_IMAGE}, then copy its
# kernel BIN, whatever CONFIG_KERNEL_BIN_NAME is, to zvisor_payload.bin in its
# zephyr build directory and verify zephyr_image_info.h.
# zvisor_sysbuild_add_guest() calls it.
function(zvisor_sysbuild_export_payload)
  cmake_parse_arguments(PARSE_ARGV 0 arg "" "APPLICATION" "")
  _zvisor_check_arguments(zvisor_sysbuild_export_payload APPLICATION)
  if(NOT TARGET "${arg_APPLICATION}")
    message(FATAL_ERROR "zvisor_sysbuild_export_payload: unknown image '${arg_APPLICATION}'")
  endif()
  set_config_bool("${arg_APPLICATION}" CONFIG_BUILD_OUTPUT_BIN y)
  set_config_bool("${arg_APPLICATION}" CONFIG_BUILD_OUTPUT_INFO_HEADER y)
  add_dependencies("${DEFAULT_IMAGE}" "${arg_APPLICATION}")
  # The kernel file names are known once Sysbuild has configured the image.
  cmake_language(EVAL CODE
    "cmake_language(DEFER DIRECTORY [[${CMAKE_SOURCE_DIR}]]
                    CALL _zvisor_export_payload [[${arg_APPLICATION}]] [[${DEFAULT_IMAGE}]])"
  )
endfunction()

# Usage:
#   zvisor_sysbuild_add_guest(APPLICATION <name> SOURCE_DIR <dir> BOARD <board>
#                             VM_IDS <id>... [CONF_FILES <file>...]
#                             [OVERLAY_FILES <file>...] [ALIGNMENT <pow2>])
#
# Build the Zephyr application in SOURCE_DIR as the Guest image of VMs
# VM_IDS. The Guest uses its board DTS, application overlays and prj.conf.
# CONF_FILES and OVERLAY_FILES precede the corresponding user-supplied files.
# Relative paths are relative to APP_DIR.
function(zvisor_sysbuild_add_guest)
  cmake_parse_arguments(PARSE_ARGV 0 arg "" "APPLICATION;SOURCE_DIR;BOARD;ALIGNMENT"
                        "VM_IDS;CONF_FILES;OVERLAY_FILES"
  )
  _zvisor_check_arguments(zvisor_sysbuild_add_guest APPLICATION SOURCE_DIR BOARD VM_IDS)
  _zvisor_vm_ids(ids ${arg_VM_IDS})
  _zvisor_image_alignment(alignment "${arg_ALIGNMENT}")
  set(guest "${arg_APPLICATION}")
  set(guests "$CACHE{${DEFAULT_IMAGE}_ZVISOR_SYSBUILD_GUESTS}")
  foreach(record IN LISTS guests)
    string(REPLACE "|" ";" fields "${record}")
    list(GET fields 1 csv_ids)
    string(REPLACE "," ";" used "${csv_ids}")
    foreach(id IN LISTS ids)
      if(id IN_LIST used)
        message(FATAL_ERROR "zvisor_sysbuild_add_guest: VM ${id} already has a Guest")
      endif()
    endforeach()
  endforeach()

  cmake_path(ABSOLUTE_PATH arg_SOURCE_DIR BASE_DIRECTORY "${APP_DIR}" NORMALIZE)
  foreach(kind CONF_FILES OVERLAY_FILES)
    set(${kind})
    foreach(file IN LISTS arg_${kind})
      cmake_path(ABSOLUTE_PATH file BASE_DIRECTORY "${APP_DIR}" NORMALIZE)
      list(APPEND ${kind} "${file}")
    endforeach()
  endforeach()

  ExternalZephyrProject_Add(
    APPLICATION "${guest}"
    SOURCE_DIR "${arg_SOURCE_DIR}"
    BOARD "${arg_BOARD}"
    BUILD_ONLY TRUE
  )
  _zvisor_compose_guest_files(${guest}_EXTRA_CONF_FILE ${CONF_FILES})
  _zvisor_compose_guest_files(${guest}_EXTRA_DTC_OVERLAY_FILE ${OVERLAY_FILES})
  set(managed "$CACHE{ZVISOR_SYSBUILD_MANAGED_GUESTS}")
  if(NOT guest IN_LIST managed)
    list(APPEND managed "${guest}")
    set(ZVISOR_SYSBUILD_MANAGED_GUESTS "${managed}" CACHE INTERNAL "ZVisor-managed Sysbuild Guests")
  endif()
  zvisor_sysbuild_export_payload(APPLICATION "${guest}")
  zvisor_sysbuild_watch_dts()
  ExternalProject_Get_Property("${guest}" BINARY_DIR)
  list(JOIN ids "," csv_ids)
  set(record "${guest}|${csv_ids}|${BINARY_DIR}/zephyr|${alignment}")
  list(APPEND guests "${record}")
  set(${DEFAULT_IMAGE}_ZVISOR_SYSBUILD_GUESTS "${guests}" CACHE INTERNAL "ZVisor Sysbuild Guests")
endfunction()
