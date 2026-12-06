/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>

#include <zephyr/arch/arm64/esr.h>
#include <zephyr/logging/log.h>
#include <zephyr/zvisor/internal/arch.h>
#include <zephyr/zvisor/internal/vm.h>

#include "arm64.h"

LOG_MODULE_REGISTER(zvisor_arm64_psci, CONFIG_ZVISOR_ARM64_PSCI_LOG_LEVEL);

#define PSCI_FN_VERSION        0x84000000U
#define PSCI_FN_CPU_SUSPEND32  0x84000001U
#define PSCI_FN_CPU_SUSPEND64  0xc4000001U
#define PSCI_FN_CPU_OFF        0x84000002U
#define PSCI_FN_CPU_ON32       0x84000003U
#define PSCI_FN_CPU_ON64       0xc4000003U
#define PSCI_FN_AFFINITY32     0x84000004U
#define PSCI_FN_AFFINITY64     0xc4000004U
#define PSCI_FN_MIGRATE_TYPE   0x84000006U
#define PSCI_FN_SYSTEM_OFF     0x84000008U
#define PSCI_FN_SYSTEM_RESET   0x84000009U

#define PSCI_SUCCESS           0
#define PSCI_NOT_SUPPORTED    (-1)
#define PSCI_INVALID_PARAMS   (-2)
#define PSCI_DENIED           (-3)
#define PSCI_ALREADY_ON       (-4)
#define PSCI_ON_PENDING       (-5)
#define PSCI_INTERNAL_FAILURE (-6)

#define PSCI_AFFINITY_ON         0
#define PSCI_AFFINITY_OFF        1
#define PSCI_AFFINITY_ON_PENDING 2

static int32_t cpu_on(const struct zvisor_vm *vm, uint64_t id, uint64_t entry_gpa,
		      uint64_t context)
{
	struct zvisor_vcpu_boot boot = {
		.entry_gpa = entry_gpa,
		.args = {context},
	};
	const struct zvisor_vcpu *target;
	int ret;

	if ((entry_gpa & 3ULL) != 0ULL) {
		return PSCI_INVALID_PARAMS;
	}
	target = zvisor_vcpu_get_by_id(vm, id);
	if (target == NULL) {
		return PSCI_INVALID_PARAMS;
	}
	ret = zvisor_vcpu_power_on(target, &boot);
	switch (ret) {
	case 0:
		return PSCI_SUCCESS;
	case -EALREADY:
		return PSCI_ALREADY_ON;
	case -EINPROGRESS:
		return PSCI_ON_PENDING;
	case -ECANCELED:
		return PSCI_DENIED;
	case -EINVAL:
	case -EFAULT:
		return PSCI_INVALID_PARAMS;
	default:
		return PSCI_INTERNAL_FAILURE;
	}
}

struct psci_affinity_ctx {
	uint64_t affinity;
	uint64_t mask;
	int32_t result;
};

static bool affinity_info_cb(const struct zvisor_vcpu *vcpu,
			     const struct zvisor_vcpu_status *status,
			     void *user_data)
{
	struct psci_affinity_ctx *ctx = user_data;

	if ((vcpu->config->id & ctx->mask) != (ctx->affinity & ctx->mask)) {
		return true;
	}
	if (!status->vm_running || status->vm_stopping ||
	    status->vm_fault_pending) {
		ctx->result = PSCI_AFFINITY_OFF;
		return false;
	}
	if (status->online) {
		ctx->result = PSCI_AFFINITY_ON;
		return false;
	}
	if (status->starting) {
		ctx->result = PSCI_AFFINITY_ON_PENDING;
	} else {
		if (ctx->result == PSCI_INVALID_PARAMS) {
			ctx->result = PSCI_AFFINITY_OFF;
		}
	}
	return true;
}

static int32_t affinity_info(const struct zvisor_vm *vm, uint64_t affinity, uint64_t level)
{
	struct psci_affinity_ctx ctx;
	int ret;

	if (level > 3ULL) {
		return PSCI_INVALID_PARAMS;
	}
	ctx = (struct psci_affinity_ctx){
		.affinity = affinity,
		.mask = (GENMASK64(23, 0) | GENMASK64(39, 32)) &
			~BIT64_MASK((uint32_t)level * 8U),
		.result = PSCI_INVALID_PARAMS,
	};
	ret = zvisor_vm_vcpu_status_foreach(vm, affinity_info_cb, &ctx);
	if (ret != 0) {
		return PSCI_INVALID_PARAMS;
	}
	return ctx.result;
}

int zvisor_arm64_psci_handle(const struct zvisor_vcpu *vcpu,
			     enum zvisor_exit_reason *reason)
{
	const struct zvisor_vm *vm = vcpu->vm;
	struct arm64_vcpu_context *ctx = &zvisor_arm64_vcpu_arch(vcpu)->ctx;
	uint32_t function = (uint32_t)ctx->regs[0];
	uint64_t arg1 = ctx->regs[1];
	uint64_t arg2 = ctx->regs[2];
	uint64_t arg3 = ctx->regs[3];
	int32_t result = PSCI_NOT_SUPPORTED;

	/* HVC has advanced ELR; an SMC trapped by HCR.TSC has not. */
	if (GET_ESR_EC(ctx->exit.esr) == ARM64_ESR_EC_SMC64) {
		if (ctx->pc > UINT64_MAX - sizeof(uint32_t)) {
			return -ERANGE;
		}
		ctx->pc += sizeof(uint32_t);
	}
	if ((function & BIT(30)) == 0U) {
		arg1 = (uint64_t)(uint32_t)arg1;
		arg2 = (uint64_t)(uint32_t)arg2;
		arg3 = (uint64_t)(uint32_t)arg3;
	}
	if ((GET_ESR_ISS(ctx->exit.esr) & 0xffffULL) != 0ULL) {
		goto out;
	}
	switch (function) {
	case PSCI_FN_VERSION:
		result = 2; /* PSCI 0.2 CPU lifecycle operations. */
		break;
	case PSCI_FN_CPU_ON32:
	case PSCI_FN_CPU_ON64:
		result = cpu_on(vm, arg1, arg2, arg3);
		LOG_DBG("vm%u vcpu%" PRIu64 " pcpu%u: PSCI CPU_ON target=%" PRIu64
			" entry=%#" PRIx64 " ret=%d",
			vm->config->id, ctx->vmpidr, ctx->lcpu, arg1, arg2, result);
		break;
	case PSCI_FN_CPU_OFF:
		LOG_DBG("vm%u vcpu%" PRIu64 " pcpu%u: PSCI CPU_OFF", vm->config->id,
			ctx->vmpidr, ctx->lcpu);
		if (vcpu == vm->config->boot.vcpu) {
			result = PSCI_DENIED;
			break;
		}
		*reason = ZVISOR_EXIT_CPU_OFF;
		return 1;
	case PSCI_FN_AFFINITY32:
	case PSCI_FN_AFFINITY64:
		result = affinity_info(vm, arg1, arg2);
		break;
	case PSCI_FN_CPU_SUSPEND32:
	case PSCI_FN_CPU_SUSPEND64:
		/* Only the default retentive standby state is implemented. */
		result = PSCI_INVALID_PARAMS;
		if (arg1 == 0ULL) {
			ctx->regs[0] = (uint64_t)PSCI_SUCCESS;
			/*
			 * An interrupt that is already pending must wake the
			 * vCPU instead of parking it with no further event.
			 */
			*reason = gicv3_virt_cpu_has_pending(
					  &zvisor_arm64_vm_arch(vm)->vgic.state,
					  zvisor_vcpu_index_get(vcpu)) ?
				  ZVISOR_EXIT_IRQ : ZVISOR_EXIT_WAIT;
			return 1;
		}
		break;
	case PSCI_FN_MIGRATE_TYPE:
		result = 2; /* No resident Trusted OS. */
		break;
	case PSCI_FN_SYSTEM_OFF:
		LOG_DBG("vm%u vcpu%" PRIu64 " pcpu%u: PSCI SYSTEM_OFF", vm->config->id,
			ctx->vmpidr, ctx->lcpu);
		*reason = ZVISOR_EXIT_SYSTEM_OFF;
		return 1;
	case PSCI_FN_SYSTEM_RESET:
		LOG_DBG("vm%u vcpu%" PRIu64 " pcpu%u: PSCI SYSTEM_RESET", vm->config->id,
			ctx->vmpidr, ctx->lcpu);
		*reason = ZVISOR_EXIT_SYSTEM_RESET;
		return 1;
	default:
		break;
	}
out:
	ctx->regs[0] = (uint64_t)(int64_t)result;
	return 0;
}
