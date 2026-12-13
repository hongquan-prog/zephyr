# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(zvisor_shell)

include(${ZEPHYR_BASE}/cmake/modules/zvisor.cmake)

if(NOT SYSBUILD)
  message(FATAL_ERROR "The ZVisor shell test requires Sysbuild")
endif()

zvisor_bind_sysbuild_guests(TARGET app)

target_include_directories(
  app PRIVATE
  ${ZEPHYR_BASE}/subsys/zvisor/shell
  ${ZEPHYR_BASE}/subsys/zvisor
  guest/src
)
zephyr_get(ZVISOR_TEST_CONFLICT)
zephyr_get(ZVISOR_TEST_OFFLINE)
if(ZVISOR_TEST_OFFLINE)
  target_sources(app PRIVATE src/offline.c)
elseif(ZVISOR_TEST_CONFLICT)
  target_sources(app PRIVATE src/conflict.c)
else()
  target_sources(app PRIVATE src/main.c)
endif()
