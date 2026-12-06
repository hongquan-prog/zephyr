/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ZVisor internal vCPU descriptors and control contract.
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VCPU_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VCPU_H_

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

struct zvisor_vm;
struct zvisor_vcpu_arch;

/**
 * @name Boot Contract and Lifecycle State
 * @{
 */

/** Sentinel for an unresolved logical CPU index. */
#define ZVISOR_LCPU_NONE UINT_MAX

/** Number of architecture-neutral Guest boot argument registers. */
#define ZVISOR_VCPU_BOOT_ARG_COUNT 4U

/** Entry point and boot arguments for the next vCPU power-on. */
struct zvisor_vcpu_boot {
	/** Guest Physical Address used for the vCPU entry. */
	uint64_t entry_gpa;
	/**
	 * Initial Guest register values defined by the boot contract.
	 *
	 * On ARM64, args[0] through args[3] populate Guest x0 through x3.
	 */
	uint64_t args[ZVISOR_VCPU_BOOT_ARG_COUNT];
};

/** vCPU lifecycle state, independent of scheduling and physical execution. */
enum zvisor_vcpu_state {
	/** Guest entry is unavailable; context preparation may be pending. */
	ZVISOR_VCPU_OFFLINE,
	/** Context is ready; the vCPU may execute, block, or wait. */
	ZVISOR_VCPU_RUNNING,
};

/** @} */

/**
 * @name vCPU Descriptors
 * @{
 */

/**
 * Immutable vCPU assignment and scheduling attributes.
 */
struct zvisor_vcpu_config {
	/**
	 * Architecture-defined vCPU identifier, unique within the VM.
	 *
	 * The architecture backend defines the identifier format and any
	 * additional constraints.
	 */
	uint64_t id;
	/** Physical CPU identity to which the vCPU thread is pinned. */
	uint64_t pcpu;
};

/**
 * Mutable vCPU state.
 *
 * Fields are private to the ZVisor core. The storage is zero-initialized by
 * the Devicetree-generated VM objects. Architecture backends must access vCPU
 * state through include/zephyr/zvisor/internal/arch.h.
 */
struct zvisor_vcpu_data {
	/** Architecture-specific vCPU state. */
	struct zvisor_vcpu_arch *arch;
	/** True while synchronous power-on preparation is in progress. */
	bool starting;
	/** True while the vCPU thread is inside zvisor_vcpu_run(). */
	bool executing;
	/** True when a Host stop request is latched for this vCPU. */
	bool stop_requested;
	/** Zephyr logical CPU index resolved from the physical assignment. */
	unsigned int lcpu;
	/** Current vCPU lifecycle state; protected by the owning VM lock. */
	enum zvisor_vcpu_state state;
	/** Active boot entry parameters; protected by the owning VM lock. */
	struct zvisor_vcpu_boot boot;
};

/**
 * Read-only vCPU object.
 *
 * Configuration and runtime state are separate so the vCPU descriptor and
 * its immutable configuration can live in ROM.
 */
struct zvisor_vcpu {
	/** Owning VM. */
	const struct zvisor_vm *vm;
	/** Immutable vCPU configuration. */
	const struct zvisor_vcpu_config *config;
	/** Mutable vCPU state. */
	struct zvisor_vcpu_data *data;
};

/** @} */

/**
 * @name vCPU Lookup and Control
 * @{
 */

/**
 * @brief Find a vCPU by its VM-local identifier.
 *
 * @param vm VM to search.
 * @param id Architecture-defined vCPU identifier.
 *
 * @return Matching vCPU, or NULL when @p vm is NULL or no match exists.
 */
const struct zvisor_vcpu *zvisor_vcpu_get_by_id(const struct zvisor_vm *vm,
						 uint64_t id);

/**
 * @brief Return a vCPU's index in its VM's vCPU array.
 *
 * @param vcpu vCPU to query; must belong to a VM.
 *
 * @return Zero-based index.
 */
size_t zvisor_vcpu_index_get(const struct zvisor_vcpu *vcpu);

/**
 * @brief Prepare and start an OFFLINE vCPU.
 *
 * The vCPU context is prepared synchronously. The vCPU is published as
 * RUNNING only after preparation succeeds and the VM is still running, and
 * the vCPU thread is woken before this function returns.
 *
 * @param vcpu Target vCPU.
 * @param boot Entry point and initial arguments.
 *
 * @retval 0 The context is prepared and the vCPU is RUNNING.
 * @retval -EINVAL @p vcpu or @p boot is NULL.
 * @retval -EFAULT The entry is not executable, aligned or backed by private RAM.
 * @retval -ECANCELED The VM is not RUNNING or a stop canceled preparation.
 * @retval -EINPROGRESS A startup request is already pending.
 * @retval -EALREADY The target is RUNNING.
 */
int zvisor_vcpu_power_on(const struct zvisor_vcpu *vcpu,
			 const struct zvisor_vcpu_boot *boot);

/**
 * @brief Read a vCPU's current lifecycle state.
 *
 * @param vcpu vCPU to query; must belong to a VM.
 *
 * @retval ZVISOR_VCPU_OFFLINE Guest entry is unavailable.
 * @retval ZVISOR_VCPU_RUNNING The vCPU may execute, block, or wait.
 */
enum zvisor_vcpu_state zvisor_vcpu_state_get(const struct zvisor_vcpu *vcpu);

/**
 * @brief Publish a wake event to a vCPU.
 *
 * Notifies the vCPU thread and sends an IPI when the target runs on another
 * CPU. @p vcpu may be NULL.
 *
 * @param vcpu Target vCPU.
 */
void zvisor_vcpu_wake(const struct zvisor_vcpu *vcpu);

/**
 * @brief Check whether a vCPU can receive Guest wake events.
 *
 * @param vcpu vCPU to query; must belong to a VM.
 *
 * @retval true The vCPU is online and no stop is requested.
 * @retval false The vCPU is OFFLINE or has a stop request.
 */
bool zvisor_vcpu_is_active(const struct zvisor_vcpu *vcpu);

/** @} */

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VCPU_H_ */
