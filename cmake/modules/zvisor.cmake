# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

# Host build API for ZVisor Guest images.
#
# Every enabled vm@<id> in the Host devicetree boots from one image bound with
# zvisor_bind_vm() or zvisor_bind_sysbuild_guests(). The binding defines the
# linker symbols zvisor_vm<id>_payload_{start,end,entry_gpa,boot_arg0..3}.

include_guard(GLOBAL)

function(_zvisor_check_arguments caller)
  if(DEFINED arg_UNPARSED_ARGUMENTS OR DEFINED arg_KEYWORDS_MISSING_VALUES)
    message(FATAL_ERROR
      "${caller}: unexpected arguments or missing values: "
      "${arg_UNPARSED_ARGUMENTS} ${arg_KEYWORDS_MISSING_VALUES}"
    )
  endif()
  foreach(key IN LISTS ARGN)
    # Test for an empty value, never for truthiness: VM ID 0 is valid.
    if("${arg_${key}}" STREQUAL "")
      message(FATAL_ERROR "${caller} requires ${key}")
    endif()
  endforeach()
endfunction()

function(_zvisor_check_target caller target)
  if(NOT TARGET "${target}")
    message(FATAL_ERROR "${caller}: unknown target '${target}'")
  endif()
endfunction()

# CMake regular expressions have no bounded repetition; lengths bound the digits.
function(_zvisor_is_uint out value max_hex_digits max_digits)
  string(LENGTH "${value}" length)
  if(value MATCHES "^0[xX][0-9a-fA-F]+$")
    math(EXPR length "${length} - 2")
    if(NOT length GREATER max_hex_digits)
      set(${out} TRUE PARENT_SCOPE)
      return()
    endif()
  elseif(value MATCHES "^(0|[1-9][0-9]*)$" AND NOT length GREATER max_digits)
    set(${out} TRUE PARENT_SCOPE)
    return()
  endif()
  set(${out} FALSE PARENT_SCOPE)
endfunction()

# Normalize VM IDs to decimal devicetree cell values.
function(_zvisor_vm_ids out)
  set(ids)
  foreach(value IN LISTS ARGN)
    _zvisor_is_uint(valid "${value}" 8 10)
    if(NOT valid)
      message(FATAL_ERROR "Invalid VM ID '${value}'")
    endif()
    math(EXPR id "${value}")
    if(id GREATER 4294967295)
      message(FATAL_ERROR "VM ID ${value} does not fit in a devicetree cell")
    elseif(id IN_LIST ids)
      message(FATAL_ERROR "VM ID ${id} is listed more than once")
    endif()
    list(APPEND ids "${id}")
  endforeach()
  set(${out} "${ids}" PARENT_SCOPE)
endfunction()

function(_zvisor_check_uint64 caller value)
  _zvisor_is_uint(valid "${value}" 16 20)
  string(LENGTH "${value}" length)
  if(NOT valid OR (length EQUAL 20 AND value STRGREATER "18446744073709551615"))
    message(FATAL_ERROR "${caller}: '${value}' is not a uint64 value")
  endif()
endfunction()

function(_zvisor_image_alignment out value)
  if("${value}" STREQUAL "")
    set(value 8)
  elseif(NOT value MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "ALIGNMENT must be a positive integer")
  endif()
  math(EXPR remainder "${value} & (${value} - 1)")
  if(NOT remainder EQUAL 0)
    message(FATAL_ERROR "ALIGNMENT must be a power of two")
  endif()
  set(${out} "${value}" PARENT_SCOPE)
endfunction()

# Usage:
#   zvisor_embed_image(TARGET <target> BIN <file> SYMBOLS <symbol>...
#                      [ALIGNMENT <pow2>] [SECTION <section>])
#
# Embed <file> once in <target>. Each <symbol> gets the global labels
# <symbol>_start and <symbol>_end around the same bytes in one assembly file.
# zvisor_bind_vm() embeds VM images with it; a boot contract without a Host VM
# description can call it directly. SECTION defaults to .rodata.<first symbol>.
function(zvisor_embed_image)
  cmake_parse_arguments(PARSE_ARGV 0 arg "" "TARGET;BIN;ALIGNMENT;SECTION" "SYMBOLS")
  _zvisor_check_arguments(zvisor_embed_image TARGET BIN SYMBOLS)
  _zvisor_check_target(zvisor_embed_image "${arg_TARGET}")
  _zvisor_image_alignment(alignment "${arg_ALIGNMENT}")
  get_property(embedded TARGET "${arg_TARGET}" PROPERTY ZVISOR_EMBEDDED_SYMBOLS)
  set(start_labels "")
  set(end_labels "")
  foreach(symbol IN LISTS arg_SYMBOLS)
    if(NOT symbol MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
      message(FATAL_ERROR "zvisor_embed_image: invalid symbol '${symbol}'")
    elseif(symbol IN_LIST embedded)
      message(FATAL_ERROR "zvisor_embed_image: ${symbol} is already embedded in ${arg_TARGET}")
    endif()
    list(APPEND embedded "${symbol}")
    foreach(edge start end)
      string(APPEND ${edge}_labels
        ".global ${symbol}_${edge}\n.type ${symbol}_${edge}, %object\n${symbol}_${edge}:\n"
      )
    endforeach()
  endforeach()
  set_property(TARGET "${arg_TARGET}" PROPERTY ZVISOR_EMBEDDED_SYMBOLS "${embedded}")

  list(GET arg_SYMBOLS 0 name)
  if("${arg_SECTION}" STREQUAL "")
    set(section ".rodata.${name}")
  elseif(arg_SECTION MATCHES "^[A-Za-z0-9_.-]+$")
    set(section "${arg_SECTION}")
  else()
    message(FATAL_ERROR "zvisor_embed_image: invalid SECTION '${arg_SECTION}'")
  endif()
  cmake_path(ABSOLUTE_PATH arg_BIN BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
  string(REPLACE "\\" "\\\\" incbin_path "${arg_BIN}")
  string(REPLACE "\"" "\\\"" incbin_path "${incbin_path}")
  set(source "${ZEPHYR_BINARY_DIR}/zvisor/images/${arg_TARGET}/${name}.S")
  configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/zvisor_image.S.in" "${source}" @ONLY)
  set_property(SOURCE "${source}" TARGET_DIRECTORY "${arg_TARGET}"
               PROPERTY OBJECT_DEPENDS "${arg_BIN}"
  )
  target_sources("${arg_TARGET}" PRIVATE "${source}")
endfunction()

# Usage:
#   zvisor_add_image(TARGET <target> NAME <name> INFO_HEADER <file> BIN <file>
#                    [ALIGNMENT <pow2>] [SECTION <section>]
#                    [DEPENDS <target-or-file>...])
#
# Register Guest image <name> on <target> for zvisor_bind_vm(). INFO_HEADER is
# the zephyr_image_info.h generated for BIN. DEPENDS names the targets or files
# that produce the image. The bytes go to SECTION, default
# .rodata.zvisor_image.<name>.
function(zvisor_add_image)
  cmake_parse_arguments(PARSE_ARGV 0 arg ""
    "TARGET;NAME;INFO_HEADER;BIN;ALIGNMENT;SECTION" "DEPENDS"
  )
  _zvisor_check_arguments(zvisor_add_image TARGET NAME INFO_HEADER BIN)
  _zvisor_check_target(zvisor_add_image "${arg_TARGET}")
  if(NOT arg_NAME MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
    message(FATAL_ERROR "zvisor_add_image NAME must be a valid C identifier: ${arg_NAME}")
  endif()
  get_property(owner GLOBAL PROPERTY ZVISOR_IMAGE_OWNER_${arg_NAME})
  if(NOT "${owner}" STREQUAL "")
    message(FATAL_ERROR "zvisor_add_image: image '${arg_NAME}' already exists on ${owner}")
  endif()
  _zvisor_image_alignment(alignment "${arg_ALIGNMENT}")
  if("${arg_SECTION}" STREQUAL "")
    set(arg_SECTION ".rodata.zvisor_image.${arg_NAME}")
  elseif(NOT arg_SECTION MATCHES "^[A-Za-z0-9_.-]+$")
    message(FATAL_ERROR "zvisor_add_image: invalid SECTION '${arg_SECTION}'")
  endif()

  set(file_deps)
  set(target_deps)
  foreach(dep IN LISTS arg_DEPENDS)
    if(TARGET "${dep}")
      list(APPEND target_deps "${dep}")
    else()
      cmake_path(ABSOLUTE_PATH dep BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
      list(APPEND file_deps "${dep}")
    endif()
  endforeach()
  cmake_path(ABSOLUTE_PATH arg_INFO_HEADER BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
  cmake_path(ABSOLUTE_PATH arg_BIN BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)

  # Bring the image up to date in the directory that declares its producers.
  set(inputs "${arg_TARGET}_zvisor_image_${arg_NAME}")
  add_custom_target("${inputs}" DEPENDS "${arg_BIN}" "${arg_INFO_HEADER}" ${file_deps})
  if(NOT "${target_deps}" STREQUAL "")
    add_dependencies("${inputs}" ${target_deps})
  endif()
  set_property(GLOBAL PROPERTY ZVISOR_IMAGE_OWNER_${arg_NAME} "${arg_TARGET}")
  set_property(TARGET "${arg_TARGET}" APPEND PROPERTY ZVISOR_IMAGES "${arg_NAME}")
  set_target_properties("${arg_TARGET}" PROPERTIES
    ZVISOR_IMAGE_${arg_NAME}_INFO_HEADER "${arg_INFO_HEADER}"
    ZVISOR_IMAGE_${arg_NAME}_BIN "${arg_BIN}"
    ZVISOR_IMAGE_${arg_NAME}_ALIGNMENT "${alignment}"
    ZVISOR_IMAGE_${arg_NAME}_SECTION "${arg_SECTION}"
  )
endfunction()

function(_zvisor_defer_finalize)
  get_property(scheduled GLOBAL PROPERTY ZVISOR_FINALIZE_SCHEDULED)
  if(NOT scheduled)
    set_property(GLOBAL PROPERTY ZVISOR_FINALIZE_SCHEDULED TRUE)
    # Application subdirectories may still add bindings until the top level ends.
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _zvisor_finalize_vm_images)
  endif()
endfunction()

# Usage:
#   zvisor_bind_vm(TARGET <target> VM_IDS <id>... IMAGE <name>
#                  [BOOT_ARGS <arg>...] [GUEST_EDT <edt.pickle>])
#
# BOOT_ARGS supplies up to four uint64 values to each VM. With GUEST_EDT, check
# the compiled devicetree and its sibling .config against each VM in zvisor.json.
function(zvisor_bind_vm)
  cmake_parse_arguments(PARSE_ARGV 0 arg ""
    "TARGET;IMAGE;GUEST_EDT" "VM_IDS;BOOT_ARGS"
  )
  _zvisor_check_arguments(zvisor_bind_vm TARGET IMAGE VM_IDS)
  _zvisor_check_target(zvisor_bind_vm "${arg_TARGET}")
  get_property(images TARGET "${arg_TARGET}" PROPERTY ZVISOR_IMAGES)
  if(NOT arg_IMAGE IN_LIST images)
    message(FATAL_ERROR "zvisor_bind_vm: unknown image '${arg_IMAGE}' on ${arg_TARGET}")
  endif()
  list(LENGTH arg_BOOT_ARGS count)
  if(count GREATER 4)
    message(FATAL_ERROR "zvisor_bind_vm: BOOT_ARGS accepts up to four uint64 values")
  endif()
  foreach(value IN LISTS arg_BOOT_ARGS)
    _zvisor_check_uint64(zvisor_bind_vm "${value}")
  endforeach()
  if(NOT "${arg_GUEST_EDT}" STREQUAL "")
    cmake_path(ABSOLUTE_PATH arg_GUEST_EDT BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" NORMALIZE)
  endif()
  _zvisor_vm_ids(ids ${arg_VM_IDS})

  get_property(bound GLOBAL PROPERTY ZVISOR_BOUND_VMS)
  foreach(id IN LISTS ids)
    if(id IN_LIST bound)
      get_property(owner GLOBAL PROPERTY ZVISOR_VM_${id}_TARGET)
      message(FATAL_ERROR "zvisor_bind_vm: VM ${id} is already bound on ${owner}")
    endif()
    set_property(GLOBAL PROPERTY ZVISOR_VM_${id}_TARGET "${arg_TARGET}")
    set_property(GLOBAL PROPERTY ZVISOR_VM_${id}_BOOT_ARGS "${arg_BOOT_ARGS}")
    set_property(GLOBAL PROPERTY ZVISOR_VM_${id}_GUEST_EDT "${arg_GUEST_EDT}")
    set_property(TARGET "${arg_TARGET}" APPEND PROPERTY ZVISOR_IMAGE_${arg_IMAGE}_VMS "${id}")
  endforeach()
  set_property(GLOBAL APPEND PROPERTY ZVISOR_BOUND_VMS ${ids})
  get_property(targets GLOBAL PROPERTY ZVISOR_BOUND_TARGETS)
  if(NOT arg_TARGET IN_LIST targets)
    set_property(GLOBAL APPEND PROPERTY ZVISOR_BOUND_TARGETS "${arg_TARGET}")
  endif()
  _zvisor_defer_finalize()
endfunction()

# Usage:
#   zvisor_bind_sysbuild_guests(TARGET <target>)
#
# Bind every Guest that the Sysbuild sysbuild.cmake added with
# zvisor_sysbuild_add_guest(). Check the compiled Guest EDT, kernel
# configuration, and image info header against each VM's assignment before
# embedding the image once.
function(zvisor_bind_sysbuild_guests)
  cmake_parse_arguments(PARSE_ARGV 0 arg "" "TARGET" "")
  _zvisor_check_arguments(zvisor_bind_sysbuild_guests TARGET)
  _zvisor_check_target(zvisor_bind_sysbuild_guests "${arg_TARGET}")
  if(NOT SYSBUILD)
    message(FATAL_ERROR "zvisor_bind_sysbuild_guests requires a Sysbuild build")
  endif()
  zephyr_get(ZVISOR_SYSBUILD_GUESTS SYSBUILD LOCAL)
  foreach(guest IN LISTS ZVISOR_SYSBUILD_GUESTS)
    string(REPLACE "|" ";" fields "${guest}")
    list(LENGTH fields count)
    if(NOT count EQUAL 4)
      message(FATAL_ERROR "Malformed ZVisor Sysbuild Guest record '${guest}'")
    endif()
    list(GET fields 0 app)
    list(GET fields 1 csv_ids)
    list(GET fields 2 guest_dir)
    list(GET fields 3 alignment)
    string(REPLACE "," ";" ids "${csv_ids}")
    string(MAKE_C_IDENTIFIER "${app}" image)
    zvisor_add_image(TARGET "${arg_TARGET}" NAME "${image}" ALIGNMENT "${alignment}"
      INFO_HEADER "${guest_dir}/include/public/zephyr_image_info.h"
      BIN "${guest_dir}/zvisor_payload.bin"
    )
    zvisor_bind_vm(TARGET "${arg_TARGET}" VM_IDS ${ids} IMAGE "${image}"
      GUEST_EDT "${guest_dir}/edt.pickle"
    )
  endforeach()
  # An enabled VM without a Guest fails here, also when no Guest is registered.
  _zvisor_defer_finalize()
endfunction()

function(_zvisor_finalize_vm_images)
  if(NOT CONFIG_ZVISOR)
    message(FATAL_ERROR "VM image binding requires CONFIG_ZVISOR")
  endif()
  set(resources "${ZEPHYR_BINARY_DIR}/zvisor/zvisor.json")
  get_property(bound GLOBAL PROPERTY ZVISOR_BOUND_VMS)
  if(NOT EXISTS "${resources}")
    if(NOT "${bound}" STREQUAL "")
      message(FATAL_ERROR "VM image binding requires a zephyr,zvisor devicetree container")
    endif()
    return()
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${resources}")
  file(READ "${resources}" topology)
  string(JSON count LENGTH "${topology}" vms)
  set(enabled)
  if(count GREATER 0)
    math(EXPR last "${count} - 1")
    foreach(index RANGE ${last})
      string(JSON id GET "${topology}" vms ${index} id)
      list(APPEND enabled "${id}")
    endforeach()
  endif()
  foreach(id IN LISTS enabled)
    if(NOT id IN_LIST bound)
      message(FATAL_ERROR "Enabled ZVisor VM ${id} has no Guest image; bind one with "
                          "zvisor_bind_vm() or zvisor_sysbuild_add_guest()")
    endif()
  endforeach()
  foreach(id IN LISTS bound)
    if(NOT id IN_LIST enabled)
      message(FATAL_ERROR "ZVisor VM ${id} has an image binding but is not enabled in ${resources}")
    endif()
  endforeach()

  get_property(targets GLOBAL PROPERTY ZVISOR_BOUND_TARGETS)
  foreach(target IN LISTS targets)
    _zvisor_embed_vm_images("${target}" "${resources}")
  endforeach()
endfunction()

function(_zvisor_embed_vm_images target resources)
  set(dir "${ZEPHYR_BINARY_DIR}/zvisor/images/${target}")
  set(scripts "${ZEPHYR_BASE}/scripts/zvisor")
  set(entry_script "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/zvisor_gen_entry.cmake")
  set(checker "${scripts}/dts/validate.py")
  set(entries)
  set(inputs)
  get_property(images TARGET "${target}" PROPERTY ZVISOR_IMAGES)
  foreach(image IN LISTS images)
    get_property(ids TARGET "${target}" PROPERTY ZVISOR_IMAGE_${image}_VMS)
    if("${ids}" STREQUAL "")
      continue()
    endif()
    foreach(key INFO_HEADER BIN ALIGNMENT SECTION)
      string(TOLOWER "${key}" var)
      get_property(${var} TARGET "${target}" PROPERTY ZVISOR_IMAGE_${image}_${key})
    endforeach()
    list(APPEND inputs "${target}_zvisor_image_${image}")

    set(symbols "zvisor_image_${image}")
    foreach(id IN LISTS ids)
      list(APPEND symbols "zvisor_vm${id}_payload")
      set(entry "${dir}/vm${id}_entry.S")
      set(entry_args
        "-DZVISOR_JSON=${resources}"
        "-DVM_ID=${id}"
        "-DINFO_HEADER=${info_header}"
        "-DBIN=${bin}"
        "-DOUTPUT=${entry}"
      )
      get_property(boot_args GLOBAL PROPERTY ZVISOR_VM_${id}_BOOT_ARGS)
      if(NOT "${boot_args}" STREQUAL "")
        list(JOIN boot_args "," boot_args_csv)
        list(APPEND entry_args "-DBOOT_ARGS=${boot_args_csv}")
      endif()

      set(check)
      set(check_deps)
      get_property(edt GLOBAL PROPERTY ZVISOR_VM_${id}_GUEST_EDT)
      if(NOT "${edt}" STREQUAL "")
        cmake_path(GET edt PARENT_PATH guest_dir)
        set(shared_ids ${ids})
        list(REMOVE_ITEM shared_ids "${id}")
        set(shared_options)
        foreach(peer IN LISTS shared_ids)
          list(APPEND shared_options --shared-vm-id "${peer}")
        endforeach()
        set(check COMMAND "${PYTHON_EXECUTABLE}" "${checker}" --edt-pickle "${edt}"
                  --zvisor "${resources}" --vm-id "${id}" --config "${guest_dir}/.config"
                  ${shared_options}
        )
        set(check_deps "${checker}" "${edt}" "${guest_dir}/.config"
                       "${scripts}/dts/extract.py" "${scripts}/dts/zvisorlib.py"
        )
      endif()

      add_custom_command(OUTPUT "${entry}"
        ${check}
        COMMAND "${CMAKE_COMMAND}" ${entry_args} -P "${entry_script}"
        DEPENDS "${resources}" "${bin}" "${info_header}" ${check_deps} "${entry_script}"
        COMMENT "Checking ZVisor VM ${id} image ${image}"
        VERBATIM
      )
      list(APPEND entries "${entry}")
    endforeach()
    # One translation unit holds the bytes and every VM label for them.
    zvisor_embed_image(TARGET "${target}" BIN "${bin}" SYMBOLS ${symbols}
      ALIGNMENT "${alignment}" SECTION "${section}"
    )
  endforeach()

  # The entry rules live in this directory, which may differ from the target's.
  add_custom_target("${target}_zvisor_vm_entries" DEPENDS ${entries})
  add_dependencies("${target}_zvisor_vm_entries" ${inputs})
  add_dependencies("${target}" "${target}_zvisor_vm_entries")
  target_sources("${target}" PRIVATE ${entries})
endfunction()
