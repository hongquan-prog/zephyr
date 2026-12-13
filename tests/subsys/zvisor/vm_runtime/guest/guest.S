/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include "guest_layout.h"

/* EL1 Guest with interrupts masked: only the Host wake path and Host IPIs
 * return control to the Host. The MMU stays off, so mailbox accesses bypass
 * the data cache. The Guest consumes command bytes from the Host command word
 * and counts its events in the status words:
 *
 *   b  poll the emulated GICD without WFI until 's' arrives; counts busy
 *   e  wait in a WFE loop until a command arrives, then echo it; counts wfe
 *   i  compute forever with no exit of its own; counts spin
 *   a  report secondary AFFINITY_INFO as a PSCI result
 *   n  start a secondary that waits; reports the PSCI result
 *   q  start a secondary that calls CPU_OFF; reports the PSCI result
 *   o  call boot CPU_OFF; reports the PSCI result
 *   d  call PSCI SYSTEM_OFF on the boot vCPU; must not return
 *   D  start a secondary that calls PSCI SYSTEM_OFF; must not return
 *   r  call PSCI SYSTEM_RESET on the boot vCPU; must not return
 *   R  start a secondary that calls PSCI SYSTEM_RESET; must not return
 *   h  start a secondary that waits for 'r' before requesting SYSTEM_RESET
 *   z  enable Group 1 and SGI 1, then enter PSCI standby; counts suspend
 *   t  verify clean vtimer/vGIC state, arm virtual timer, count vtimer on PPI 27
 *   p  leave an immediately-asserted virtual timer pending; counts vtimer_pending
 *   l  arm a future virtual timer and sleep in WFI; counts vtimer_long
 *   f  access unmapped memory and fault
 *   any other byte counts an echo
 *
 * Every boot counts boots in private RAM, which restart must clear. Outside
 * those modes the Guest counts waits before each WFI.
 *
 * x19 holds the mailbox and x23 the last consumed command word. The IRQ
 * handler clobbers only x20 to x22.
 */
.section .text
.global vm_runtime_guest_entry
.equ GUEST_GICD, 0x08000000
.equ GUEST_GICR_SGI, 0x080b0000
.equ GICR_ISENABLER0, 0x100
.equ GICR_IPRIORITYR, 0x400
.equ PSCI_CPU_OFF, 0x84000002
.equ PSCI_CPU_SUSPEND, 0x84000001
.equ PSCI_CPU_ON, 0xc4000003
.equ PSCI_AFFINITY_INFO, 0xc4000004
.equ PSCI_SYSTEM_OFF, 0x84000008
.equ PSCI_SYSTEM_RESET, 0x84000009

/* Increment the status word at \offset; \tmp is clobbered. */
.macro count offset, tmp
	ldr \tmp, [x19, #\offset]
	add \tmp, \tmp, #1
	str \tmp, [x19, #\offset]
	dmb sy
.endm

vm_runtime_guest_entry:
	msr daifset, #15
	cbnz x0, secondary_wait
	mov x19, #GUEST_MAILBOX
	mov w23, wzr
	count GUEST_BOOTS, w2

wfi_mode:
	ldr w2, [x19, #GUEST_CMD]
	cmp w2, w23
	b.ne command
	count GUEST_WAITS, w2
	wfi
	b wfi_mode

command:
	mov w23, w2
	and w2, w2, #0xff
	cmp w2, #'b'
	b.eq busy_mode
	cmp w2, #'e'
	b.eq wfe_mode
	cmp w2, #'i'
	b.eq spin_mode
	cmp w2, #'a'
	b.eq affinity_mode
	cmp w2, #'n'
	b.eq cpu_on_mode
	cmp w2, #'q'
	b.eq secondary_off_mode
	cmp w2, #'o'
	b.eq cpu_off_mode
	cmp w2, #'d'
	b.eq system_off_mode
	cmp w2, #'D'
	b.eq secondary_system_off_mode
	cmp w2, #'r'
	b.eq system_reset_mode
	cmp w2, #'R'
	b.eq secondary_system_reset_mode
	cmp w2, #'h'
	b.eq delayed_reset_mode
	cmp w2, #'z'
	b.eq suspend_mode
	cmp w2, #'t'
	b.eq vtimer_mode
	cmp w2, #'p'
	b.eq vtimer_pending_mode
	cmp w2, #'l'
	b.eq vtimer_long_mode
	cmp w2, #'f'
	b.eq fault_mode
	count GUEST_ECHOES, w2
	b wfi_mode

busy_mode:
	/* Every GICD_CTLR read is an emulated MMIO exit handled inside the
	 * architecture run loop; the vCPU thread never returns to its wait.
	 */
	count GUEST_BUSY, w2
	mov x5, #GUEST_GICD
1:
	ldr w6, [x5]
	ldr w2, [x19, #GUEST_CMD]
	cmp w2, w23
	b.eq 1b
	mov w23, w2
	and w2, w2, #0xff
	cmp w2, #'s'
	b.ne 1b
	b wfi_mode

wfe_mode:
	count GUEST_WFE, w2
1:
	wfe
	ldr w2, [x19, #GUEST_CMD]
	cmp w2, w23
	b.eq 1b
	mov w23, w2
	count GUEST_ECHOES, w2
	b wfi_mode

spin_mode:
	count GUEST_SPIN, w2
	mov x3, #1
1:
	add x3, x3, #1
	eor x3, x3, x3, lsr #7
	b 1b

affinity_mode:
	ldr w0, =PSCI_AFFINITY_INFO
	mov x1, #1
	mov x2, #0
	b psci_call

cpu_on_mode:
	adr x2, secondary_wait
	b cpu_on_call

secondary_off_mode:
	adr x2, secondary_off
	b cpu_on_call

delayed_reset_mode:
	adr x2, delayed_reset
	b cpu_on_call

secondary_system_reset_mode:
	adr x2, secondary_system_reset
	b cpu_on_call

secondary_system_off_mode:
	adr x2, secondary_system_off
cpu_on_call:
	ldr w0, =PSCI_CPU_ON
	mov x1, #1
	mov x3, #1
	b psci_call

cpu_off_mode:
	ldr w0, =PSCI_CPU_OFF
psci_call:
	hvc #0
	/* Publish the result before its sequence number. */
	str w0, [x19, #GUEST_PSCI_RESULT]
	dmb sy
	count GUEST_PSCI_SEQ, w2
	b wfi_mode

system_off_mode:
	ldr w0, =PSCI_SYSTEM_OFF
	hvc #0
	b unexpected_return

system_reset_mode:
	ldr w0, =PSCI_SYSTEM_RESET
	hvc #0
	b unexpected_return

suspend_mode:
	/* Enable GICD_CTLR.EnableGrp1NS. */
	mov x5, #GUEST_GICD
	ldr w6, [x5]
	orr w6, w6, #2
	str w6, [x5]
	/* Enable SGI 1 in this vCPU's redistributor. */
	mov x5, #GUEST_GICR_SGI
	mov w6, #2
	str w6, [x5, #GICR_ISENABLER0]
	dsb sy
	mov x0, #1
	msr ICC_IGRPEN1_EL1, x0
	isb
	/* Keep IRQs masked and enter the default PSCI standby state. */
	msr daifset, #15
	count GUEST_SUSPEND, w2
	ldr w0, =PSCI_CPU_SUSPEND
	mov x1, #0
	mov x2, #0
	mov x3, #0
	b psci_call

fault_mode:
	mov x0, #0
	ldr x0, [x0]
	b unexpected_return

secondary_off:
	mov x19, #GUEST_MAILBOX
	count GUEST_SECONDARY, w2
	ldr w0, =PSCI_CPU_OFF
	hvc #0
	b unexpected_return

delayed_reset:
	mov x19, #GUEST_MAILBOX
1:
	ldrb w2, [x19, #GUEST_CMD]
	cmp w2, #'r'
	b.ne 1b
secondary_system_reset:
	mov x19, #GUEST_MAILBOX
	count GUEST_SECONDARY, w2
	b system_reset_mode

secondary_system_off:
	mov x19, #GUEST_MAILBOX
	count GUEST_SECONDARY, w2
	ldr w0, =PSCI_SYSTEM_OFF
	hvc #0
unexpected_return:
	count GUEST_UNEXPECTED, w2
secondary_wait:
	wfi
	b secondary_wait

vtimer_mode:
	/* A fresh or reset vCPU must not carry a live timer or a counted IRQ. */
	mrs x0, cntv_ctl_el0
	tbnz x0, #0, vtimer_fail
	ldr w0, [x19, #GUEST_VTIMER]
	cbnz w0, vtimer_fail

	adr x0, vectors
	msr vbar_el1, x0
	isb

	/* Enable virtual GICD Group 1 NS and PPI 27 on vCPU 0. */
	mov x5, #GUEST_GICD
	ldr w6, [x5]
	orr w6, w6, #2
	str w6, [x5]
	mov x5, #GUEST_GICR_SGI
	mov w6, #0xa0
	strb w6, [x5, #(GICR_IPRIORITYR + 27)]
	mov w6, #(1 << 27)
	str w6, [x5, #GICR_ISENABLER0]
	dsb sy

	mov x0, #0xff
	msr ICC_PMR_EL1, x0
	mov x0, #1
	msr ICC_IGRPEN1_EL1, x0
	isb

	/* Unmask briefly before arming to catch any stale pending IRQ. */
	msr daifclr, #2
	isb
	nop
	msr daifset, #2
	isb
	ldr w0, [x19, #GUEST_VTIMER]
	cbnz w0, vtimer_fail

	/* Arm the virtual timer for ~2 ms and wait in WFI for PPI 27. */
	mrs x0, cntfrq_el0
	lsr x0, x0, #9
	msr cntv_tval_el0, x0
	mov x0, #1
	msr cntv_ctl_el0, x0
	isb
	msr daifclr, #2
	isb
1:
	ldr w0, [x19, #GUEST_VTIMER]
	cbnz w0, 2f
	wfi
	b 1b
2:
	msr daifset, #15
	isb
	b wfi_mode

vtimer_fail:
	msr daifset, #15
	isb
	count GUEST_UNEXPECTED, w2
	b wfi_mode

vtimer_pending_mode:
	/* Leave an asserted virtual timer and enabled PPI 27 pending. */
	mov x5, #GUEST_GICD
	ldr w6, [x5]
	orr w6, w6, #2
	str w6, [x5]
	mov x5, #GUEST_GICR_SGI
	mov w6, #(1 << 27)
	str w6, [x5, #GICR_ISENABLER0]
	dsb sy
	msr daifset, #15
	mov x0, #-1
	msr cntv_tval_el0, x0
	mov x0, #1
	msr cntv_ctl_el0, x0
	isb
	count GUEST_VTIMER_PENDING, w2
1:
	wfi
	b 1b

vtimer_long_mode:
	/* Arm a future virtual timer so the Host wake timer stays active. */
	mov x5, #GUEST_GICD
	ldr w6, [x5]
	orr w6, w6, #2
	str w6, [x5]
	mov x5, #GUEST_GICR_SGI
	mov w6, #(1 << 27)
	str w6, [x5, #GICR_ISENABLER0]
	dsb sy
	msr daifset, #15
	mrs x0, cntfrq_el0
	lsl x0, x0, #1
	msr cntv_tval_el0, x0
	mov x0, #1
	msr cntv_ctl_el0, x0
	isb
	count GUEST_VTIMER_LONG, w2
1:
	wfi
	b 1b

irq_handler:
	mrs x20, ICC_IAR1_EL1
	isb
	cmp x20, #27
	b.ne vtimer_spurious
	msr cntv_ctl_el0, xzr
	isb
	msr ICC_EOIR1_EL1, x20
	isb
	count GUEST_VTIMER, w22
	eret

vtimer_spurious:
	count GUEST_UNEXPECTED, w22
	msr ICC_EOIR1_EL1, x20
	isb
	eret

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
