# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

zephyr_library_sources_ifdef(CONFIG_ARM64_STAGE2 stage2.c)
zephyr_library_sources_ifdef(CONFIG_ARM64_VTIMER vtimer.c)
