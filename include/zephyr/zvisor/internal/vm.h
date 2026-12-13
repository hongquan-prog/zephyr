/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ZVisor VM objects and lifecycle.
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VM_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VM_H_

#include <stdbool.h>
#include <stddef.h>

#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/types.h>

#include <zephyr/zvisor/internal/vaddr.h>
#include <zephyr/zvisor/internal/vcpu.h>
#include <zephyr/zvisor/zvisor.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

struct zvisor_vdev;
struct zvisor_vm_arch;

/**
 * @name VM Configuration and Descriptors
 * @{
 */

/**
 * @brief Convert a VM lifecycle state to its bitmask flag.
 *
 * @param state Lifecycle state enumerator from @ref zvisor_vm_state.
 *
 * @return Single-bit mask corresponding to @p state.
 */
#define ZVISOR_VM_STATE_BIT(state) BIT(state)

/** Describe one Guest image embedded in the Host image. */
struct zvisor_payload {
	/** First byte of the embedded image. */
	const uint8_t *start;
	/** Byte immediately after the embedded image. */
	const uint8_t *end;
	/** Guest Physical Address where the image is copied. */
	uint64_t load_gpa;
};

/** Boot vCPU and the entry contract that starts one VM. */
struct zvisor_vm_vcpu_boot {
	/** vCPU that starts the Guest. */
	const struct zvisor_vcpu *vcpu;
	/** Entry point and arguments applied when the VM starts. */
	struct zvisor_vcpu_boot params;
};

/** One directly assigned physical interrupt owned by a VM. */
struct zvisor_passthrough {
	/** Physical interrupt identifier. */
	uint32_t host_irq;
	/** Guest interrupt identifier. */
	uint32_t guest_irq;
	/** Guest-visible interrupt priority. */
	uint8_t priority;
};

/** Immutable identity, topology and resources of one VM. */
struct zvisor_vm_config {
	/** Identifier unique within the static VM set. */
	uint32_t id;
	/** Non-empty array of vCPUs owned by this VM. */
	const struct zvisor_vcpu *vcpus;
	/** Number of entries in @ref vcpus. */
	size_t vcpu_count;
	/** Boot vCPU and its initial entry contract. */
	struct zvisor_vm_vcpu_boot boot;
	/** Virtual devices owned by this VM, or NULL. */
	const struct zvisor_vdev *vdevs;
	/** Number of entries in @ref vdevs. */
	size_t vdev_count;
	/** Directly assigned physical interrupts owned by this VM, or NULL. */
	const struct zvisor_passthrough *passthroughs;
	/** Number of entries in @ref passthroughs. */
	size_t passthrough_count;
	/** Virtual address space owned by this VM. */
	const struct zvisor_vaddr *vaddr;
	/** Guest image copied before the boot vCPU enters the VM. */
	struct zvisor_payload payload;
};

/** Resolved mapping of one vCPU physical CPU. */
struct zvisor_vm_cpu {
	/** Physical CPU identity from the immutable VM configuration. */
	uint64_t pcpu;
	/** Zephyr logical CPU index; ZVISOR_LCPU_NONE when unresolved. */
	unsigned int lcpu;
};

/** Guest-initiated asynchronous VM power transition. */
enum zvisor_vm_power_action {
	/** No pending power action. */
	ZVISOR_VM_POWER_NONE,
	/** Stop the VM cleanly (PSCI SYSTEM_OFF). */
	ZVISOR_VM_POWER_OFF,
	/** Reset and restart the VM (PSCI SYSTEM_RESET). */
	ZVISOR_VM_POWER_RESET,
};

/**
 * Storage for mutable VM state.
 *
 * Fields are private to the ZVisor core. The storage is zero-initialized by
 * the Devicetree-generated VM objects. Architecture backends must access VM
 * state through include/zephyr/zvisor/internal/arch.h.
 */
struct zvisor_vm_data {
	/** Architecture-specific runtime state. */
	struct zvisor_vm_arch *arch;
	/** Protects state, references, and every vCPU state and boot. */
	struct k_spinlock lock;
	/** Serializes complete lifecycle transactions. */
	struct k_mutex control_mutex;
	/** Persistent fault notification signaled when fault_pending or FAULTED is set. */
	struct k_event fault_event;
	/** Last admitted operation completed while the VM was stopping. */
	struct k_sem ops_drained;
	/** Number of currently admitted asynchronous VM operations. */
	uint32_t active_ops;
	/** True when the VM belongs to the static VM set loaded at boot. */
	atomic_t managed;
	/** Current lifecycle state. */
	enum zvisor_vm_state state;
	/** Guest power request handled by this VM's parked boot vCPU thread. */
	enum zvisor_vm_power_action power_action;
	/** Limits the wait for the boot vCPU to take over a power request. */
	struct k_timer power_timer;
	/** Shared by the handoff and the subsequent stop operation. */
	k_timepoint_t power_deadline;
	/** True when a Host stop request is latched for this VM. */
	bool stop_requested;
	/** True when a fault is latched and awaiting recovery. */
	bool fault_pending;
	/** Resolved mapping of every vCPU physical CPU. */
	struct zvisor_vm_cpu cpus[CONFIG_MP_MAX_NUM_CPUS];
	/** Number of entries in @ref cpus. */
	size_t cpu_count;
};

/**
 * Read-only VM object.
 *
 * The descriptor and immutable configuration can live in ROM, while mutable
 * state is referenced separately. This keeps the object const and iterable,
 * following the Zephyr device model.
 */
struct zvisor_vm {
	/** Immutable configuration. */
	const struct zvisor_vm_config *config;
	/** Mutable runtime state. */
	struct zvisor_vm_data *data;
};

/** @} */

/**
 * @name VM State and Notification Helpers
 * @{
 */

/**
 * @brief Return a VM's index in the static VM set.
 *
 * @param vm VM to query; must be registered in the static section.
 *
 * @return Zero-based index.
 */
static inline size_t zvisor_vm_index_get(const struct zvisor_vm *vm)
{
	STRUCT_SECTION_START_EXTERN(zvisor_vm);

	return (size_t)(vm - STRUCT_SECTION_START(zvisor_vm));
}

/**
 * @brief Notify a VM that an interrupt or device event may be ready.
 *
 * @param vm VM to wake.
 */
void zvisor_vm_wake(const struct zvisor_vm *vm);

/**
 * @brief Read a VM's lifecycle state.
 *
 * The VM must be published; use zvisor_vm_is_published() before calling this
 * function for a descriptor that may not be registered.
 *
 * @param vm VM to query.
 *
 * @retval ZVISOR_VM_DEFINED Configuration is accepted; runtime resources are
 *         not allocated.
 * @retval ZVISOR_VM_READY Runtime resources are ready; the Guest is not running.
 * @retval ZVISOR_VM_RUNNING vCPU threads may execute the Guest.
 * @retval ZVISOR_VM_STOPPED Guest execution stopped without a reported fault.
 * @retval ZVISOR_VM_FAULTED A lifecycle or Guest execution failure requires recovery.
 */
enum zvisor_vm_state zvisor_vm_state_get(const struct zvisor_vm *vm);

/**
 * @brief Return a stable diagnostic name for a lifecycle state.
 *
 * @param state State to describe.
 *
 * @return Constant string; unknown values return "UNKNOWN".
 */
const char *zvisor_vm_state_str(enum zvisor_vm_state state);

/**
 * @brief Check whether a VM has been published by ZVisor.
 *
 * @param vm VM to query.
 *
 * @retval true The VM is registered and has a public lifecycle state.
 * @retval false The VM is unregistered or @p vm is NULL.
 */
bool zvisor_vm_is_published(const struct zvisor_vm *vm);

/**
 * @brief Check whether a VM has a latched fault.
 *
 * The latch closes admission immediately. It remains set after FAULTED is
 * published and is cleared when reset publishes READY.
 *
 * @param vm VM to query.
 *
 * @retval true A fault is latched.
 * @retval false No fault is latched, or @p vm is NULL.
 */
bool zvisor_vm_fault_pending(const struct zvisor_vm *vm);

/** @} */

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VM_H_ */
