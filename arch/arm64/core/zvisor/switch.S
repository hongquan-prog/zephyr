/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/arch/arm64/esr.h>
#include <zephyr/arch/arm64/zvisor.h>
#include <zephyr/arm64_vcpu_context_offsets.h>

_ASM_FILE_PROLOGUE

#define VCPU_REGS_OFFSET \
	__struct_arm64_vcpu_context_regs_OFFSET
#define VCPU_SP_EL1_OFFSET \
	__struct_arm64_vcpu_context_el1_sp_el1_OFFSET
#define VCPU_PC_OFFSET \
	__struct_arm64_vcpu_context_pc_OFFSET
#define VCPU_PSTATE_OFFSET \
	__struct_arm64_vcpu_context_pstate_OFFSET
#define VCPU_EXIT_ESR_OFFSET \
	__struct_arm64_vcpu_context_exit_esr_OFFSET
#define VCPU_EXIT_FAR_OFFSET \
	__struct_arm64_vcpu_context_exit_far_OFFSET
#define VCPU_EXIT_HPFAR_OFFSET \
	__struct_arm64_vcpu_context_exit_hpfar_OFFSET
#define VCPU_HOST_RETURN_OFFSET \
	__struct_arm64_vcpu_context_host_return_OFFSET
#define VCPU_EXIT_TYPE_OFFSET \
	__struct_arm64_vcpu_context_exit_type_OFFSET
#define VCPU_FP_OFFSET \
	__struct_arm64_vcpu_context_fp_OFFSET

/* Frame layout for arm64_vcpu_run() callee-saved registers and lazy FP state. */
#define VCPU_RUN_HOST_FP_OFF	96
#define VCPU_RUN_TPIDR_EL2_OFF	104
/* Paired stp/ldp slot: fp_loaded at 112 and saved cptr_el2 at 120. */
#define VCPU_RUN_FP_LOADED_OFF	112
#define VCPU_RUN_FRAME_SIZE	128

.macro save_vcpu_exit exit_type
	/* Preserve x0-x3 while locating the active vCPU context on the EL2 stack. */
	sub	sp, sp, #32
	stp	x0, x1, [sp, #0]
	stp	x2, x3, [sp, #16]

	mrs	x0, tpidr_el2
	cbnz	x0, 1f
0:
	/* A lower-EL exception without an active vCPU context is fail-closed. */
	b	0b

1:
	ldp	x1, x2, [sp, #0]
	str	x1, [x0, #(VCPU_REGS_OFFSET + 0)]
	str	x2, [x0, #(VCPU_REGS_OFFSET + 8)]
	ldp	x1, x2, [sp, #16]
	str	x1, [x0, #(VCPU_REGS_OFFSET + 16)]
	str	x2, [x0, #(VCPU_REGS_OFFSET + 24)]
	add	sp, sp, #32

	stp	x4, x5, [x0, #(VCPU_REGS_OFFSET + 32)]
	stp	x6, x7, [x0, #(VCPU_REGS_OFFSET + 48)]
	stp	x8, x9, [x0, #(VCPU_REGS_OFFSET + 64)]
	stp	x10, x11, [x0, #(VCPU_REGS_OFFSET + 80)]
	stp	x12, x13, [x0, #(VCPU_REGS_OFFSET + 96)]
	stp	x14, x15, [x0, #(VCPU_REGS_OFFSET + 112)]
	stp	x16, x17, [x0, #(VCPU_REGS_OFFSET + 128)]
	stp	x18, x19, [x0, #(VCPU_REGS_OFFSET + 144)]
	stp	x20, x21, [x0, #(VCPU_REGS_OFFSET + 160)]
	stp	x22, x23, [x0, #(VCPU_REGS_OFFSET + 176)]
	stp	x24, x25, [x0, #(VCPU_REGS_OFFSET + 192)]
	stp	x26, x27, [x0, #(VCPU_REGS_OFFSET + 208)]
	stp	x28, x29, [x0, #(VCPU_REGS_OFFSET + 224)]
	str	x30, [x0, #(VCPU_REGS_OFFSET + 240)]

	mrs	x1, sp_el1
	str	x1, [x0, #VCPU_SP_EL1_OFFSET]
	mrs	x1, elr_el2
	str	x1, [x0, #VCPU_PC_OFFSET]
	mrs	x1, spsr_el2
	str	x1, [x0, #VCPU_PSTATE_OFFSET]
	mrs	x1, esr_el2
	str	x1, [x0, #VCPU_EXIT_ESR_OFFSET]
	mrs	x1, far_el2
	str	x1, [x0, #VCPU_EXIT_FAR_OFFSET]
	mrs	x1, hpfar_el2
	str	x1, [x0, #VCPU_EXIT_HPFAR_OFFSET]

	mov	x1, #\exit_type
	str	w1, [x0, #VCPU_EXIT_TYPE_OFFSET]
	ldr	x1, [x0, #VCPU_HOST_RETURN_OFFSET]
	br	x1
.endm

GTEXT(arm64_vcpu_run)
SECTION_FUNC(TEXT, arm64_vcpu_run)
	/* Keep the EL2 Host ABI and stack alignment intact across ERET. */
	sub	sp, sp, #VCPU_RUN_FRAME_SIZE
	stp	x19, x20, [sp, #0]
	stp	x21, x22, [sp, #16]
	stp	x23, x24, [sp, #32]
	stp	x25, x26, [sp, #48]
	stp	x27, x28, [sp, #64]
	stp	x29, x30, [sp, #80]
	mrs	x2, tpidr_el2
	stp	x1, x2, [sp, #VCPU_RUN_HOST_FP_OFF]
	/*
	 * Defer FP/SIMD save/restore until the Guest executes its first
	 * FP/SIMD instruction. Save the EL2 CPTR value with TFP cleared and
	 * track lazy FP ownership in the trampoline frame.
	 */
	mrs	x3, cptr_el2
	bic	x3, x3, #CPTR_TFP_BIT
	stp	xzr, x3, [sp, #VCPU_RUN_FP_LOADED_OFF]
	orr	x3, x3, #CPTR_TFP_BIT
	msr	cptr_el2, x3

	mov	x19, x0
	msr	tpidr_el2, x19
	adr	x1, .Larm64_vcpu_host_return
	str	x1, [x19, #VCPU_HOST_RETURN_OFFSET]

.Larm64_vcpu_enter:
	ldr	x1, [x19, #VCPU_SP_EL1_OFFSET]
	msr	sp_el1, x1
	ldr	x1, [x19, #VCPU_PC_OFFSET]
	msr	elr_el2, x1
	ldr	x1, [x19, #VCPU_PSTATE_OFFSET]
	msr	spsr_el2, x1
	dsb	sy
	isb

	mov	x18, x19
	ldp	x0, x1, [x18, #(VCPU_REGS_OFFSET + 0)]
	ldp	x2, x3, [x18, #(VCPU_REGS_OFFSET + 16)]
	ldp	x4, x5, [x18, #(VCPU_REGS_OFFSET + 32)]
	ldp	x6, x7, [x18, #(VCPU_REGS_OFFSET + 48)]
	ldp	x8, x9, [x18, #(VCPU_REGS_OFFSET + 64)]
	ldp	x10, x11, [x18, #(VCPU_REGS_OFFSET + 80)]
	ldp	x12, x13, [x18, #(VCPU_REGS_OFFSET + 96)]
	ldp	x14, x15, [x18, #(VCPU_REGS_OFFSET + 112)]
	ldp	x16, x17, [x18, #(VCPU_REGS_OFFSET + 128)]
	ldp	x19, x20, [x18, #(VCPU_REGS_OFFSET + 152)]
	ldp	x21, x22, [x18, #(VCPU_REGS_OFFSET + 168)]
	ldp	x23, x24, [x18, #(VCPU_REGS_OFFSET + 184)]
	ldp	x25, x26, [x18, #(VCPU_REGS_OFFSET + 200)]
	ldp	x27, x28, [x18, #(VCPU_REGS_OFFSET + 216)]
	ldp	x29, x30, [x18, #(VCPU_REGS_OFFSET + 232)]
	ldr	x18, [x18, #(VCPU_REGS_OFFSET + 144)]
	eret

.Larm64_vcpu_host_return:
	mov	x19, x0
	ldp	x1, x2, [sp, #VCPU_RUN_FP_LOADED_OFF]
	cbnz	x1, .Larm64_vcpu_fp_save

	/*
	 * Lazily switch FP/SIMD on the Guest's first trapped FP/SIMD access
	 * and resume directly at the trapped PC without returning to C.
	 */
	ldr	w3, [x19, #VCPU_EXIT_TYPE_OFFSET]
	cmp	w3, #ARM64_VCPU_EXIT_SYNC
	b.ne	.Larm64_vcpu_fp_done
	/* Do not re-enter lazily if the trap came from AArch32 state (M[4]=1). */
	ldr	x3, [x19, #VCPU_PSTATE_OFFSET]
	tbnz	x3, #4, .Larm64_vcpu_fp_done
	ldr	x3, [x19, #VCPU_EXIT_ESR_OFFSET]
	ubfx	x3, x3, #ESR_EC_SHIFT, #ARM64_ESR_EC_WIDTH
	cmp	x3, #ARM64_ESR_EC_FP_ASIMD
	b.ne	.Larm64_vcpu_fp_done

	/* Permit EL2 and Guest FP/SIMD, switch state, and re-execute. */
	msr	cptr_el2, x2
	isb
	ldr	x0, [sp, #VCPU_RUN_HOST_FP_OFF]
	bl	z_arm64_fpu_save
	add	x0, x19, #VCPU_FP_OFFSET
	bl	z_arm64_fpu_restore
	mov	x1, #1
	str	x1, [sp, #VCPU_RUN_FP_LOADED_OFF]
	b	.Larm64_vcpu_enter

.Larm64_vcpu_fp_save:
	/* Save Guest FP/SIMD and restore Host state before returning to C. */
	add	x0, x19, #VCPU_FP_OFFSET
	bl	z_arm64_fpu_save
	ldr	x0, [sp, #VCPU_RUN_HOST_FP_OFF]
	bl	z_arm64_fpu_restore
	b	.Larm64_vcpu_return_host

.Larm64_vcpu_fp_done:
	/* Restore EL2 FP/SIMD access before returning to Host C code. */
	msr	cptr_el2, x2
	isb

.Larm64_vcpu_return_host:
	/* Keep Guest EL1 thread registers visible until C saves them. */
	ldr	x1, [sp, #VCPU_RUN_TPIDR_EL2_OFF]
	msr	tpidr_el2, x1
	mov	x0, #0

	ldp	x19, x20, [sp, #0]
	ldp	x21, x22, [sp, #16]
	ldp	x23, x24, [sp, #32]
	ldp	x25, x26, [sp, #48]
	ldp	x27, x28, [sp, #64]
	ldp	x29, x30, [sp, #80]
	add	sp, sp, #VCPU_RUN_FRAME_SIZE
	ret

GTEXT(arm64_vcpu_sync_exit)
SECTION_FUNC(TEXT, arm64_vcpu_sync_exit)
	save_vcpu_exit ARM64_VCPU_EXIT_SYNC

GTEXT(arm64_vcpu_irq_exit)
SECTION_FUNC(TEXT, arm64_vcpu_irq_exit)
	save_vcpu_exit ARM64_VCPU_EXIT_IRQ

GTEXT(arm64_vcpu_fiq_exit)
SECTION_FUNC(TEXT, arm64_vcpu_fiq_exit)
	save_vcpu_exit ARM64_VCPU_EXIT_FIQ

GTEXT(arm64_vcpu_serror_exit)
SECTION_FUNC(TEXT, arm64_vcpu_serror_exit)
	save_vcpu_exit ARM64_VCPU_EXIT_SERROR
