/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <gen_offset.h>

#include "switch.h"

BUILD_ASSERT(sizeof(((struct arm64_vcpu_exit *)0)->type) == sizeof(uint32_t),
	     "ARM64 vCPU exit type must be 32-bit");

GEN_ABS_SYM_BEGIN(arm64_vcpu_context_offset_abs_syms)

GEN_NAMED_OFFSET_STRUCT(arm64_vcpu_context, regs, regs);
GEN_NAMED_OFFSET_STRUCT(arm64_vcpu_context, el1.sp_el1, el1_sp_el1);
GEN_NAMED_OFFSET_STRUCT(arm64_vcpu_context, pc, pc);
GEN_NAMED_OFFSET_STRUCT(arm64_vcpu_context, pstate, pstate);
GEN_NAMED_OFFSET_STRUCT(arm64_vcpu_context, exit.esr, exit_esr);
GEN_NAMED_OFFSET_STRUCT(arm64_vcpu_context, exit.far, exit_far);
GEN_NAMED_OFFSET_STRUCT(arm64_vcpu_context, exit.hpfar, exit_hpfar);
GEN_NAMED_OFFSET_STRUCT(arm64_vcpu_context, exit.type, exit_type);
GEN_NAMED_OFFSET_STRUCT(arm64_vcpu_context, host_return, host_return);
GEN_NAMED_OFFSET_STRUCT(arm64_vcpu_context, fp, fp);

GEN_ABS_SYM_END
