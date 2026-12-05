/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>

_ASM_FILE_PROLOGUE

/*
 * All synthetic EL1 Guests share one page-aligned section so the single page
 * mapped by the Stage-2 tests covers every stub. Keep the section shorter
 * than one page.
 */
.section .text.arm64_test_guest, "ax"
.align 12

GTEXT(arm64_test_guest_hvc)
arm64_test_guest_hvc:
	mov	x0, #0x5a
	hvc	#0
	b	.

GTEXT(arm64_test_guest_dabt)
arm64_test_guest_dabt:
	movz	x1, #0xdead, lsl #16
	ldr	x2, [x1]
	b	.

GTEXT(arm64_test_guest_wfi)
arm64_test_guest_wfi:
	mov	x0, #0x3c
	wfi
	b	.

GTEXT(arm64_test_guest_icc)
arm64_test_guest_icc:
	mrs	x0, ICC_IAR1_EL1
	b	.

GTEXT(arm64_test_guest_gic_unmask)
arm64_test_guest_gic_unmask:
	msr	ICC_IGRPEN1_EL1, x0
	msr	ICC_PMR_EL1, x1
	isb
	hvc	#0
	/* The Host queues an interrupt while the CPU interface masks it. */
	mrs	x2, ICC_IAR1_EL1
	mov	x0, #1
	msr	ICC_IGRPEN1_EL1, x0
	mov	x1, #0xff
	msr	ICC_PMR_EL1, x1
	isb
	mrs	x3, ICC_IAR1_EL1
	hvc	#0
	b	.

GTEXT(arm64_test_guest_gic_disable)
arm64_test_guest_gic_disable:
	mov	x0, #1
	msr	ICC_IGRPEN1_EL1, x0
	mov	x0, #0xff
	msr	ICC_PMR_EL1, x0
	isb
	hvc	#0
	/* x0 is the PPI mask; x1/x6 point to ICENABLER0/GICR_CTLR. */
	str	w0, [x1]
	dsb	sy
	ldr	w4, [x6]
	isb
	mrs	x2, ICC_IAR1_EL1
	hvc	#0
	sub	x1, x1, #0x80
	str	w0, [x1]
	dsb	sy
	isb
	mrs	x3, ICC_IAR1_EL1
	hvc	#0
	msr	ICC_EOIR1_EL1, x3
	isb
	hvc	#0
	mrs	x5, ICC_IAR1_EL1
	hvc	#0
	b	.

GTEXT(arm64_test_guest_work)
arm64_test_guest_work:
	/* Bound the workload so a missing Host timer produces a test failure. */
	mrs	x1, CNTFRQ_EL0
	lsr	x1, x1, #2
	mrs	x2, CNTVCT_EL0
	add	x2, x2, x1
1:
	mrs	x3, CNTVCT_EL0
	cmp	x3, x2
	b.lo	1b
	hvc	#0
	b	.

GTEXT(arm64_test_guest_el0_aarch32)
arm64_test_guest_el0_aarch32:
	movz	x1, #0xdead, lsl #16
	adr	x2, .Laarch32_guest
	msr	elr_el1, x2
	mov	x2, #0x3d0
	msr	spsr_el1, x2
	isb
	eret

.Laarch32_guest:
	.inst	0xE5910000	/* AArch32 ldr r0, [r1] */
	b	.

GTEXT(arm64_test_guest_end)
arm64_test_guest_end:

.if (. - arm64_test_guest_hvc) > 4096
.error "arm64_vcpu synthetic Guests exceed one page"
.endif

/* This separate page is mapped to GPA zero by the zero-entry test. */
.section .text.arm64_test_guest_zero, "ax"
.align 12
GTEXT(arm64_test_guest_zero)
arm64_test_guest_zero:
	mov	x0, #0x5a
	hvc	#0
	b	.
