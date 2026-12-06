/*
 * Copyright (c) 2019 Carlo Caione <ccaione@baylibre.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * ARM64 Cortex-A ISRs wrapper
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <offsets_short.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/sw_isr_table.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include "macro_priv.inc"

_ASM_FILE_PROLOGUE

GDATA(_sw_isr_table)
GDATA(_thread_dummy)

/*
 * Wrapper around ISRs when inserted in software ISR table
 *
 * When inserted in the vector table, _isr_wrapper() demuxes the ISR table
 * using the running interrupt number as the index, and invokes the registered
 * ISR with its corresponding argument. When returning from the ISR, it
 * determines if a context switch needs to happen.
 */

GTEXT(_isr_wrapper)
SECTION_FUNC(TEXT, _isr_wrapper)

	/* ++_current_cpu->nested to be checked by arch_is_in_isr() */
	get_cpu	x0
	ldr	w1, [x0, #___cpu_t_nested_OFFSET]
	add	w2, w1, #1
	str	w2, [x0, #___cpu_t_nested_OFFSET]

	/* If not nested: switch to IRQ stack and save current sp on it. */
	cbnz	w1, 1f
	ldr	x1, [x0, #___cpu_t_irq_stack_OFFSET]
	mov	x2, sp
	mov	sp, x1
	str	x2, [sp, #-16]!
#if defined(CONFIG_ARM64_SAFE_EXCEPTION_STACK)
	sub	x1, x1, #CONFIG_ISR_STACK_SIZE
	str	x1, [x0, #_cpu_offset_to_current_stack_limit]
#endif
1:
#ifdef CONFIG_SCHED_THREAD_USAGE
	bl	z_sched_usage_stop
#endif

#ifdef CONFIG_TRACING
	bl	sys_trace_isr_enter
#endif

	/* Get active IRQ number from the interrupt controller */
#if !defined(CONFIG_ARM_CUSTOM_INTERRUPT_CONTROLLER)
	bl	arm_gic_get_active
#else
	bl	z_soc_irq_get_active
#endif /* !CONFIG_ARM_CUSTOM_INTERRUPT_CONTROLLER */

	/* Preserve original IAR value */
	str	x0, [sp, #-16]!

#if defined(CONFIG_ZVISOR_ARM64)
	/* Only SPIs (32..1019) can be routed; skip local and spurious INTIDs. */
	cmp	x0, #GIC_SPI_INT_BASE
	b.lo	2f
	cmp	x0, #1020
	b.hs	2f
	/* A routed Guest interrupt owns its EOI and skips Host dispatch. */
	bl	zvisor_arm64_irq_enter
	tbz	w0, #0, 2f
	add	sp, sp, #16
#ifdef CONFIG_TRACING
	bl	sys_trace_isr_exit
#endif
	b	z_arm64_irq_done
2:
	ldr	x0, [sp]
#endif

#if CONFIG_GIC_VER == 2 && defined(CONFIG_SMP)
	/* Mask out GICC_IAR.CPUID [12:10] */
	bic	x0, x0, #0x1c00
#endif

#if CONFIG_GIC_VER >= 3
	/*
	 * Ignore Special INTIDs 1020..1023 see 2.2.1 of Arm Generic Interrupt Controller
	 * Architecture Specification GIC architecture version 3 and version 4
	 */
	cmp	x0, 1019
	b.le	oob
	cmp	x0, 1023
	b.gt	oob
	b	spurious_continue

oob:
#endif
	/* IRQ out of bounds */
	mov	x1, #(CONFIG_NUM_IRQS - 1)
	cmp	x0, x1
	b.hi	spurious_continue

	/* Retrieve the interrupt service routine */
	ldr	x1, =_sw_isr_table
	add	x1, x1, x0, lsl #4	/* table is 16-byte wide */
	ldp	x0, x3, [x1] /* arg in x0, ISR in x3 */

	/*
	 * Call the ISR. Unmask and mask again the IRQs to support nested
	 * exception handlers
	 */
	msr	daifclr, #(DAIFCLR_IRQ_BIT)
	blr	x3
	msr	daifset, #(DAIFSET_IRQ_BIT)

spurious_continue:

	/* Retrieve original IAR value */
	ldr	x0, [sp], #16

	/* Signal end-of-interrupt */
#if !defined(CONFIG_ARM_CUSTOM_INTERRUPT_CONTROLLER)
	bl	arm_gic_eoi
#else
	bl	z_soc_irq_eoi
#endif /* !CONFIG_ARM_CUSTOM_INTERRUPT_CONTROLLER */

#ifdef CONFIG_TRACING
	bl	sys_trace_isr_exit
#endif

GTEXT(z_arm64_irq_done)
z_arm64_irq_done:
	/* if (--_current_cpu->nested != 0) exit */
	get_cpu	x0
	ldr	w1, [x0, #___cpu_t_nested_OFFSET]
	subs	w1, w1, #1
	str	w1, [x0, #___cpu_t_nested_OFFSET]
	bne	exit

	/* No more nested: retrieve the task's stack. */
	ldr	x1, [sp]
	mov	sp, x1

	/* retrieve pointer to the current thread */
	ldr	x1, [x0, #___cpu_t_current_OFFSET]

#if defined(CONFIG_ARM64_SAFE_EXCEPTION_STACK)
	/* arch_curr_cpu()->arch.current_stack_limit = thread->arch.stack_limit */
	ldr	x2, [x1, #_thread_offset_to_stack_limit]
	str	x2, [x0, #_cpu_offset_to_current_stack_limit]
#endif

	/*
	 * Get next thread to schedule with z_get_next_switch_handle().
	 * We pass it a NULL as we didn't save the whole thread context yet.
	 * If no scheduling is necessary then NULL will be returned.
	 */
	str	x1, [sp, #-16]!
	mov	x0, xzr
	bl	z_get_next_switch_handle
	ldr	x1, [sp], #16
	cbz	x0, exit

	/*
	 * Switch thread
	 * x0: new thread
	 * x1: old thread
	 */
	bl	z_arm64_context_switch

exit:
#ifdef CONFIG_STACK_SENTINEL
	bl	z_check_stack_sentinel
#endif
	b	z_arm64_exit_exc


/*
 * Dispatch an interrupt that was acknowledged by ICC_IAR1_EL1 outside the
 * normal exception entry path, for example when a Host interrupt wins the
 * race against an INTID routed to a Guest.
 *
 * x0 carries the acknowledged INTID. The handler runs on the IRQ stack with
 * arch_is_in_isr() true, exactly like _isr_wrapper(), but returns to the
 * caller instead of scheduling: the caller is thread context that
 * re-evaluates scheduling on its own.
 */
GTEXT(z_arm64_irq_dispatch)
SECTION_FUNC(TEXT, z_arm64_irq_dispatch)
	mrs	x4, daif
	msr	daifset, #(DAIFSET_IRQ_BIT)

	/* ++_current_cpu->nested, switch to the IRQ stack when outermost. */
	get_cpu	x1
	ldr	w2, [x1, #___cpu_t_nested_OFFSET]
	add	w3, w2, #1
	str	w3, [x1, #___cpu_t_nested_OFFSET]
	cbnz	w2, 1f

	/*
	 * The caller is thread context, so build an arch_esf for it before
	 * switching stacks. _isr_wrapper() saves the interrupted thread SP
	 * at irq_stack_top[-2] and the coredump freeze handler relies on
	 * that slot holding an ESF pointer: publish the synthesized frame
	 * there instead of clobbering the slot with DAIF.
	 *
	 * The caller's x0-x18 are not preserved across the call, so the
	 * frame records them as zero. x30 is recorded as both LR and ELR,
	 * and x29 as the frame pointer the fatal error and coredump code
	 * unwind from. As in frames built by the exception entry, the
	 * x19-x28 slots of CONFIG_EXTRA_EXCEPTION_INFO are filled only by
	 * the coredump freeze ISR, and the sp slot of
	 * CONFIG_ARM64_SAFE_EXCEPTION_STACK is used only for frames taken
	 * from EL0.
	 */
	mov	x5, sp
	sub	sp, sp, #___esf_t_SIZEOF
	mov	x6, sp
	mov	x7, sp
	add	x8, sp, #___esf_t_SIZEOF
5:	stp	xzr, xzr, [x7], #16
	cmp	x7, x8
	b.lo	5b
	str	x30, [sp, ___esf_t_x18_lr_OFFSET + 8]
#ifdef CONFIG_FRAME_POINTER
	str	x29, [sp, ___esf_t_fp_OFFSET]
#endif
	/*
	 * SPSR.M[3:0] must describe the interrupted context, not a fixed
	 * EL0t: combine CurrentEL and SPSel with the DAIF bits read above.
	 */
	mrs	x9, CurrentEL
	mrs	x10, SPSel
	orr	x9, x9, x10
	orr	x9, x9, x4
	stp	x9, x30, [sp, ___esf_t_spsr_elr_OFFSET]

	ldr	x3, [x1, #___cpu_t_irq_stack_OFFSET]
	mov	sp, x3
#if defined(CONFIG_ARM64_SAFE_EXCEPTION_STACK)
	sub	x7, x3, #CONFIG_ISR_STACK_SIZE
	str	x7, [x1, #_cpu_offset_to_current_stack_limit]
#endif
	b	2f
1:	mov	x5, #0
	mov	x6, #0
2:	sub	sp, sp, #48
	/* Keep the caller's link register across the ISR and EOI calls. */
	stp	x5, x30, [sp, #0]
	stp	x4, x0, [sp, #16]
	/* irq_stack_top[-2] is the arch_esf pointer the coredump ABI reads. */
	stp	x6, x30, [sp, #32]

#ifdef CONFIG_SCHED_THREAD_USAGE
	bl	z_sched_usage_stop
#endif

#ifdef CONFIG_TRACING
	bl	sys_trace_isr_enter
#endif
#if defined(CONFIG_SCHED_THREAD_USAGE) || defined(CONFIG_TRACING)
	ldr	x0, [sp, #24]
#endif

	/* Out-of-bounds INTIDs still require the end-of-interrupt write. */
	mov	x1, #(CONFIG_NUM_IRQS - 1)
	cmp	x0, x1
	b.hi	3f

	ldr	x1, =_sw_isr_table
	add	x1, x1, x0, lsl #4	/* table is 16-byte wide */
	ldp	x0, x3, [x1]		/* arg in x0, ISR in x3 */
	msr	daifclr, #(DAIFCLR_IRQ_BIT)
	blr	x3
	msr	daifset, #(DAIFSET_IRQ_BIT)

3:	ldr	x0, [sp, #24]
#if !defined(CONFIG_ARM_CUSTOM_INTERRUPT_CONTROLLER)
	bl	arm_gic_eoi
#else
	bl	z_soc_irq_eoi
#endif

#ifdef CONFIG_TRACING
	bl	sys_trace_isr_exit
#endif

	get_cpu	x1
	ldr	w2, [x1, #___cpu_t_nested_OFFSET]
	sub	w2, w2, #1
	str	w2, [x1, #___cpu_t_nested_OFFSET]
#ifdef CONFIG_SCHED_THREAD_USAGE
	cbnz	w2, usage_done
	ldr	x0, [x1, #___cpu_t_current_OFFSET]
	bl	z_sched_usage_start
usage_done:
#endif
	ldp	x5, x30, [sp, #0]
	ldp	x4, x0, [sp, #16]
	add	sp, sp, #48
	cbz	x5, 4f

	/*
	 * An ISR may have aborted the interrupted thread. The scheduler then
	 * replaces _current with _thread_dummy and the interrupted context is
	 * not restartable: its saved SP (x5) and the synthesized arch_esf
	 * (x6) belong to a dead thread. Do not restore them and never return
	 * to the aborted caller. Finish the switch here, on the IRQ stack
	 * with IRQs still masked, exactly as _isr_wrapper() would after an
	 * exception aborted the thread.
	 */
	get_cpu	x1
	ldr	x2, [x1, #___cpu_t_current_OFFSET]
	ldr	x3, =_thread_dummy
	cmp	x2, x3
	b.eq	6f

	mov	sp, x5
#if defined(CONFIG_ARM64_SAFE_EXCEPTION_STACK)
	ldr	x2, [x2, #_thread_offset_to_stack_limit]
	str	x2, [x1, #_cpu_offset_to_current_stack_limit]
#endif
4:	msr	daif, x4
	ret

6:	/*
	 * _thread_dummy is never runnable, so z_get_next_switch_handle()
	 * always returns a thread whose switch handle carries a complete
	 * context. z_arm64_context_switch() restores its SP, LR, exception
	 * depth, FPU state, memory domains and stack limit, and returns
	 * directly into it.
	 */
	mov	x0, xzr
	bl	z_get_next_switch_handle
	ldr	x1, =_thread_dummy
	b	z_arm64_context_switch
