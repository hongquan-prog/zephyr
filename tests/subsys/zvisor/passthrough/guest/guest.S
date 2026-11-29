/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include "guest_layout.h"

/*
 * Minimal EL1 Guest exercising real QEMU PL031 passthrough over GICv3. The
 * MMU stays off, so mailbox accesses bypass the data cache. The Guest counts
 * each step in its status words:
 *   1. Probes PL031 PID0 (0x31) through Stage-2 MMIO passthrough (pid).
 *   2. Configures virtual GICD + GIC CPU interface and arms PL031 SPI 34
 *      on vCPU 0 (armed), awaiting delivery (irq0).
 *   3. Reroutes SPI 34 to vCPU 1 via GICD_IROUTER34 and boots vCPU 1 via
 *      PSCI_CPU_ON; vCPU 1 arms PL031 (armed1), receives SPI 34 (irq1) and
 *      returns from that interrupt with its IRQs masked.
 *   4. On the Host command 'L', vCPU 0 re-arms PL031 (left_pending). SPI 34
 *      stays routed to the masked vCPU 1, so it is never acknowledged and
 *      Host stop/reset clean up a live physical SPI assertion and its route.
 * Failures count err and record their code in last_err.
 *
 * x19 holds the mailbox on both vCPUs. The IRQ handler clobbers only x20 to
 * x23.
 */
.section .text
.global guest_entry

.equ GUEST_GICD,     0x08000000
.equ GUEST_RTC,      0x09010000

.equ GICD_CTLR,       0x0000
.equ GICD_ISENABLER1, 0x0104
.equ GICD_IPRIORITYR, 0x0400
.equ GICD_IROUTER34,  0x6110

.equ PL031_DR,   0x000
.equ PL031_MR,   0x004
.equ PL031_CR,   0x00c
.equ PL031_IMSC, 0x010
.equ PL031_RIS,  0x014
.equ PL031_MIS,  0x018
.equ PL031_ICR,  0x01c
.equ PL031_PID0, 0xfe0

.equ PSCI_CPU_ON, 0xc4000003

/* Increment the status word at \offset; \tmp is clobbered. */
.macro count offset, tmp
	ldr \tmp, [x19, #\offset]
	add \tmp, \tmp, #1
	str \tmp, [x19, #\offset]
	dmb sy
.endm

/* Record error \code and count it; \tmp is clobbered. */
.macro report_error code, tmp
	mov \tmp, #\code
	str \tmp, [x19, #GUEST_LAST_ERR]
	count GUEST_ERR, \tmp
.endm

.balign 2048
vectors:
	.balign 128
	b .
	.balign 128
	b irq_handler
	.balign 128
	b .
	.balign 128
	b .
	.balign 128
	b .
	.balign 128
	b irq_handler
	.balign 128
	b .
	.balign 128
	b .

guest_entry:
	msr daifset, #15
	adr x0, vectors
	msr vbar_el1, x0
	isb
	mov x19, #GUEST_MAILBOX

	mrs x0, mpidr_el1
	and x0, x0, #0xff
	cbnz x0, vcpu1_entry

	mov x11, #GUEST_RTC

	/* Verify PL031 PID0 == 0x31 via direct Stage-2 MMIO passthrough. */
	ldr w0, [x11, #PL031_PID0]
	cmp w0, #0x31
	b.ne fail
	count GUEST_PID, w2

	/* Clear any leftover assertion from before VM reset. */
	mov w0, #1
	str wzr, [x11, #PL031_IMSC]
	str w0, [x11, #PL031_ICR]
	dsb sy

	/* Enable virtual GICD Group 1 NS and SPI 34 routed to vCPU 0. */
	mov x12, #GUEST_GICD
	mov w0, #2
	str w0, [x12, #GICD_CTLR]
	mov x0, #0
	mov x1, #GICD_IROUTER34
	str x0, [x12, x1]
	mov w0, #0xa0
	strb w0, [x12, #(GICD_IPRIORITYR + 34)]
	mov w0, #(1 << 2)
	str w0, [x12, #GICD_ISENABLER1]
	dsb sy

	mov x0, #0xff
	msr ICC_PMR_EL1, x0
	mov x0, #1
	msr ICC_IGRPEN1_EL1, x0
	isb

	bl arm_pl031
	count GUEST_ARMED, w2

wait_vcpu0_irq:
	msr daifset, #2
	isb
	ldr w5, [x19, #GUEST_IRQ0]
	cbnz w5, route_to_vcpu1
	wfi
	msr daifclr, #2
	isb
	b wait_vcpu0_irq

route_to_vcpu1:
	msr daifset, #2
	isb
	mov x12, #GUEST_GICD
	mov x0, #1
	mov x1, #GICD_IROUTER34
	str x0, [x12, x1]
	dsb sy

	ldr w0, =PSCI_CPU_ON
	mov x1, #1
	adr x2, guest_entry
	mov x3, #0
	hvc #0
	cbnz x0, fail

1:
	ldr w2, [x19, #GUEST_CMD]
	cmp w2, #GUEST_CMD_LEAVE_PENDING
	b.eq leave_pending
	dsb sy
	wfi
	b 1b

leave_pending:
	bl arm_pl031
	count GUEST_LEFT_PENDING, w2
2:
	wfi
	b 2b

vcpu1_entry:
	mov x0, #0xff
	msr ICC_PMR_EL1, x0
	mov x0, #1
	msr ICC_IGRPEN1_EL1, x0
	isb

	bl arm_pl031
	count GUEST_ARMED1, w2

	msr daifclr, #2
	isb
1:
	wfi
	b 1b

arm_pl031:
	mov x11, #GUEST_RTC
	mov w0, #1
	str w0, [x11, #PL031_ICR]
	str w0, [x11, #PL031_CR]
1:
	ldr w3, [x11, #PL031_DR]
	str w3, [x11, #PL031_MR]
	ldr w4, [x11, #PL031_RIS]
	tbz w4, #0, 1b
	str w0, [x11, #PL031_IMSC]
	dsb sy
	ret

fail:
	report_error '!', w2
1:
	wfi
	b 1b

irq_handler:
	mrs x20, ICC_IAR1_EL1
	isb
	cmp x20, #34
	b.ne spurious_irq

	mov x21, #GUEST_RTC
	ldr w22, [x21, #PL031_MIS]
	mov w23, #1
	str w23, [x21, #PL031_ICR]
	str wzr, [x21, #PL031_IMSC]
	dsb sy

	msr ICC_EOIR1_EL1, x20
	isb

	tbz w22, #0, irq_without_match
	mrs x22, mpidr_el1
	and x22, x22, #0xff
	cbnz x22, irq_on_vcpu1
	count GUEST_IRQ0, w23
	eret

irq_on_vcpu1:
	/* Return masked before reporting, so later SPI 34 assertions stay pending. */
	mrs x22, spsr_el1
	orr x22, x22, #(1 << 7)
	msr spsr_el1, x22
	count GUEST_IRQ1, w23
	eret

irq_without_match:
	report_error 'N', w23
	eret

spurious_irq:
	report_error '?', w23
	msr ICC_EOIR1_EL1, x20
	isb
	eret
