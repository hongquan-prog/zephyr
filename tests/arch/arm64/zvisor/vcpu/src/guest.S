/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <zephyr/arch/arm64/cpu.h>

_ASM_FILE_PROLOGUE

/* FP/SIMD test state: q0-q31 followed by FPSR and FPCR. */
#define ARM64_TEST_FP_FPSR_OFFSET	512
#define ARM64_TEST_FP_FPCR_OFFSET	516

.macro arm64_test_fp_load base, off=0
	ldp	q0,  q1,  [\base, #((16 *  0) + \off)]
	ldp	q2,  q3,  [\base, #((16 *  2) + \off)]
	ldp	q4,  q5,  [\base, #((16 *  4) + \off)]
	ldp	q6,  q7,  [\base, #((16 *  6) + \off)]
	ldp	q8,  q9,  [\base, #((16 *  8) + \off)]
	ldp	q10, q11, [\base, #((16 * 10) + \off)]
	ldp	q12, q13, [\base, #((16 * 12) + \off)]
	ldp	q14, q15, [\base, #((16 * 14) + \off)]
	ldp	q16, q17, [\base, #((16 * 16) + \off)]
	ldp	q18, q19, [\base, #((16 * 18) + \off)]
	ldp	q20, q21, [\base, #((16 * 20) + \off)]
	ldp	q22, q23, [\base, #((16 * 22) + \off)]
	ldp	q24, q25, [\base, #((16 * 24) + \off)]
	ldp	q26, q27, [\base, #((16 * 26) + \off)]
	ldp	q28, q29, [\base, #((16 * 28) + \off)]
	ldp	q30, q31, [\base, #((16 * 30) + \off)]
	ldr	w2, [\base, #(ARM64_TEST_FP_FPSR_OFFSET + \off)]
	ldr	w3, [\base, #(ARM64_TEST_FP_FPCR_OFFSET + \off)]
	msr	fpsr, x2
	msr	fpcr, x3
.endm

.macro arm64_test_fp_store base, off=0
	stp	q0,  q1,  [\base, #((16 *  0) + \off)]
	stp	q2,  q3,  [\base, #((16 *  2) + \off)]
	stp	q4,  q5,  [\base, #((16 *  4) + \off)]
	stp	q6,  q7,  [\base, #((16 *  6) + \off)]
	stp	q8,  q9,  [\base, #((16 *  8) + \off)]
	stp	q10, q11, [\base, #((16 * 10) + \off)]
	stp	q12, q13, [\base, #((16 * 12) + \off)]
	stp	q14, q15, [\base, #((16 * 14) + \off)]
	stp	q16, q17, [\base, #((16 * 16) + \off)]
	stp	q18, q19, [\base, #((16 * 18) + \off)]
	stp	q20, q21, [\base, #((16 * 20) + \off)]
	stp	q22, q23, [\base, #((16 * 22) + \off)]
	stp	q24, q25, [\base, #((16 * 24) + \off)]
	stp	q26, q27, [\base, #((16 * 26) + \off)]
	stp	q28, q29, [\base, #((16 * 28) + \off)]
	stp	q30, q31, [\base, #((16 * 30) + \off)]
	mrs	x2, fpsr
	mrs	x3, fpcr
	str	w2, [\base, #(ARM64_TEST_FP_FPSR_OFFSET + \off)]
	str	w3, [\base, #(ARM64_TEST_FP_FPCR_OFFSET + \off)]
.endm

/* Callee-saved FP/SIMD state: d8-d15 followed by FPCR. */
#define ARM64_TEST_FP_CALLEE_FPCR_OFFSET	64

/*
 * Enter the vCPU with a Host FP/SIMD pattern and capture the
 * AAPCS64 callee-saved Host FP/SIMD state (d8-d15 and FPCR) on exit.
 * The caller's FP control state is restored before returning.
 */
GTEXT(arm64_test_fp_enter)
arm64_test_fp_enter:
	stp	d8, d9, [sp, #-16]!
	stp	d10, d11, [sp, #-16]!
	stp	d12, d13, [sp, #-16]!
	stp	d14, d15, [sp, #-16]!
	stp	x19, x20, [sp, #-16]!
	stp	x21, x22, [sp, #-16]!
	stp	x29, x30, [sp, #-16]!
	mrs	x4, fpsr
	mrs	x5, fpcr
	stp	x4, x5, [sp, #-16]!
	mov	x19, x0
	mov	x20, x2
	arm64_test_fp_load x1
	mov	x0, x19
	mov	x1, #0
	mov	x2, #0
	bl	arm64_vcpu_enter
	mov	x21, x0
	stp	d8, d9, [x20, #0]
	stp	d10, d11, [x20, #16]
	stp	d12, d13, [x20, #32]
	stp	d14, d15, [x20, #48]
	mrs	x2, fpcr
	str	w2, [x20, #ARM64_TEST_FP_CALLEE_FPCR_OFFSET]
	ldp	x4, x5, [sp], #16
	msr	fpcr, x5
	msr	fpsr, x4
	mov	x0, x21
	ldp	x29, x30, [sp], #16
	ldp	x21, x22, [sp], #16
	ldp	x19, x20, [sp], #16
	ldp	d14, d15, [sp], #16
	ldp	d12, d13, [sp], #16
	ldp	d10, d11, [sp], #16
	ldp	d8, d9, [sp], #16
	ret

/*
 * Keep an FP/SIMD pattern live across an interrupt. The caller arms a timer
 * whose callback sets @flag; no C code runs between the load and the store,
 * so every vector register must survive the exception.
 */
GTEXT(arm64_test_fp_irq)
arm64_test_fp_irq:
	stp	d8, d9, [sp, #-16]!
	stp	d10, d11, [sp, #-16]!
	stp	d12, d13, [sp, #-16]!
	stp	d14, d15, [sp, #-16]!
	stp	x19, x20, [sp, #-16]!
	mrs	x4, daif
	mrs	x5, fpsr
	mrs	x6, fpcr
	stp	x4, x5, [sp, #-16]!
	stp	x6, xzr, [sp, #-16]!
	mov	x20, x1
	mov	x19, x2
	arm64_test_fp_load x0
	mrs	x3, CNTPCT_EL0
	mrs	x7, CNTFRQ_EL0
	lsr	x7, x7, #2
	add	x3, x3, x7
	msr	daifclr, #DAIFCLR_IRQ_BIT
1:	ldr	w2, [x19]
	cbnz	w2, 2f
	mrs	x7, CNTPCT_EL0
	cmp	x7, x3
	b.lo	1b
2:	msr	daifset, #DAIFSET_IRQ_BIT
	arm64_test_fp_store x20
	ldp	x6, xzr, [sp], #16
	ldp	x4, x5, [sp], #16
	msr	fpcr, x6
	msr	fpsr, x5
	msr	daif, x4
	ldp	x19, x20, [sp], #16
	ldp	d14, d15, [sp], #16
	ldp	d12, d13, [sp], #16
	ldp	d10, d11, [sp], #16
	ldp	d8, d9, [sp], #16
	ret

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

GTEXT(arm64_test_guest_timer_bootstrap)
arm64_test_guest_timer_bootstrap:
	mov	x1, #0x55
	msr	CNTV_CVAL_EL0, x1
	movn	x2, #0
	msr	CNTP_CVAL_EL0, x2
	mov	x0, #0x7e
	wfi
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

GTEXT(arm64_test_guest_sgi)
arm64_test_guest_sgi:
	msr	ICC_SGI1R_EL1, x0
	hvc	#0
	b	.

GTEXT(arm64_test_guest_icc_common)
arm64_test_guest_icc_common:
	mov	x0, #0x40
	msr	ICC_PMR_EL1, x0
	mrs	x0, ICC_CTLR_EL1
	orr	x0, x0, #2
	msr	ICC_CTLR_EL1, x0
	isb
	mrs	x0, ICC_CTLR_EL1
	hvc	#0
	mrs	x1, ICC_PMR_EL1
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

/* x0 is the GPA of a writable page holding the Guest FP/SIMD pattern. */
GTEXT(arm64_test_guest_fp)
arm64_test_guest_fp:
	mrs	x1, cpacr_el1
	orr	x1, x1, #(3 << 20)	/* CPACR_EL1.FPEN = 0b11 */
	msr	cpacr_el1, x1
	isb
	/* Load the pattern the Host wrote at offset 0x600 and dump the state. */
	add	x4, x0, #0x600
	arm64_test_fp_load x4
	arm64_test_fp_store x0
	hvc	#0
	/* Resumed with the Guest FP/SIMD context restored by the Host. */
	arm64_test_fp_store x0, 0x200
	hvc	#0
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
