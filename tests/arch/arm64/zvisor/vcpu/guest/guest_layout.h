/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_TESTS_ARCH_ARM64_ZVISOR_VCPU_GUEST_GUEST_LAYOUT_H_
#define ZEPHYR_TESTS_ARCH_ARM64_ZVISOR_VCPU_GUEST_GUEST_LAYOUT_H_

#include <stdint.h>

#define ZVISOR_TEST_GUEST_RAM_GPA	UINT64_C(0x40000000)
#define ZVISOR_TEST_GUEST_RAM_SIZE	UINT64_C(0x00200000)
/* Last RAM page, outside the Guest sram0 node so no image section lands there. */
#define ZVISOR_TEST_GUEST_MARKER_GPA	UINT64_C(0x401ff000)
#define ZVISOR_TEST_GUEST_MARKER_VALUE	UINT32_C(0x5a17c0de)

#endif /* ZEPHYR_TESTS_ARCH_ARM64_ZVISOR_VCPU_GUEST_GUEST_LAYOUT_H_ */
