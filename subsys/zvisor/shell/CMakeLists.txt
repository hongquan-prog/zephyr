# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

zephyr_library()
zephyr_library_sources(
  # Main command
  shell.c
  # Subcommands
  control.c
  devinfo.c
  lifecycle.c
  minfo.c
  status.c
)
zephyr_library_sources(affinity.c)
