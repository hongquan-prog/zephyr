/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

OUTPUT_ARCH(aarch64)
ENTRY(vm_runtime_guest_entry)

SECTIONS
{
	. = 0x40000000;
	.text : { *(.text*) }
	/DISCARD/ : { *(.comment) *(.note*) }
}
