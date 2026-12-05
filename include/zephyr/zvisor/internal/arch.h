/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ZVisor architecture backend internal contract.
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_ARCH_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_ARCH_H_

#include <stdbool.h>

#include <zephyr/sys/clock.h>
#include <zephyr/toolchain.h>
#include <zephyr/types.h>

#if defined(CONFIG_ZVISOR)
#include <zephyr/sys/util.h>
#include <zephyr/zvisor_generated.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

#if defined(CONFIG_ZVISOR)
/**
 * @name Static Storage Sizing
 *
 * Production builds size every static object from the exact counts and
 * per-VM maxima generated from the Host devicetree.
 * @{
 */

/** Number of static VM slots to allocate. */
#define ZVISOR_STORAGE_VM_COUNT MAX(ZVISOR_GENERATED_VM_COUNT, 1)
/** Total number of static vCPU slots across all VMs. */
#define ZVISOR_STORAGE_VCPU_COUNT MAX(ZVISOR_GENERATED_VCPU_COUNT, 1)
/** Maximum number of vCPUs owned by any single VM. */
#define ZVISOR_STORAGE_MAX_VCPUS_PER_VM MAX(ZVISOR_GENERATED_MAX_VCPUS_PER_VM, 1)
/** Maximum number of passthrough interrupts owned by any single VM. */
#define ZVISOR_STORAGE_MAX_PASSTHROUGH_PER_VM MAX(ZVISOR_GENERATED_MAX_PASSTHROUGH_PER_VM, 1)
/** Maximum number of virtual interrupts owned by any single VM. */
#define ZVISOR_STORAGE_MAX_VIRQ_PER_VM MAX(ZVISOR_GENERATED_MAX_VIRQ_PER_VM, 1)

/** @} */
#endif /* CONFIG_ZVISOR */

struct zvisor_vm;
struct zvisor_vm_arch;
struct zvisor_vcpu;
struct zvisor_vcpu_arch;
struct zvisor_vaddr_region;
struct zvisor_vcpu_boot;

/**
 * @name Guest Exit Reasons
 * @{
 */

/** Reason why Guest execution returned to the Host. */
enum zvisor_exit_reason {
	/** No exit reason has been reported yet. */
	ZVISOR_EXIT_UNKNOWN,
	/** A trapped MMIO access was not handled by a device backend. */
	ZVISOR_EXIT_UNHANDLED_MMIO,
	/** The Guest executed a wait-for-interrupt instruction. */
	ZVISOR_EXIT_WAIT,
	/**
	 * The Guest executed a wait-for-event instruction. The core currently
	 * performs a bounded timed wait (1 ms) for WFE-like events.
	 */
	ZVISOR_EXIT_WAIT_EVENT,
	/** Guest execution was interrupted or a stop request was observed. */
	ZVISOR_EXIT_IRQ,
	/** The Guest accessed an unmapped or otherwise invalid address. */
	ZVISOR_EXIT_ADDRESS_FAULT,
	/** An architecture-specific Guest exception was not handled. */
	ZVISOR_EXIT_ARCH_FAULT,
	/** The Guest requested that the current vCPU be powered off. */
	ZVISOR_EXIT_CPU_OFF,
	/** The Guest requested that the VM be powered off (PSCI SYSTEM_OFF). */
	ZVISOR_EXIT_SYSTEM_OFF,
	/** The Guest requested that the VM be reset (PSCI SYSTEM_RESET). */
	ZVISOR_EXIT_SYSTEM_RESET,
};

/** @} */

/**
 * @name Platform Initialization and Memory Operations
 * @{
 */

/**
 * @brief Return the diagnostic name of the architecture backend.
 *
 * @return Constant backend name.
 */
const char *zvisor_arch_name_get(void);

/**
 * @brief Initialize the architecture backend.
 *
 * @retval 0 Initialization succeeded.
 * @retval -ENOTSUP The architecture backend is unavailable in this build.
 */
int zvisor_arch_init(void);

/**
 * @brief Translate a Host physical CPU identity to a logical CPU index.
 *
 * @param phys Host physical CPU identity.
 * @param[out] cpu Destination for the logical index.
 *
 * @retval 0 The CPU was resolved.
 * @retval -EINVAL @p cpu is NULL.
 * @retval -ERANGE The identity cannot be represented.
 * @retval -ENOENT The CPU is not available.
 */
int zvisor_arch_cpu_phys_to_logical(uint64_t phys, unsigned int *cpu);

/**
 * @brief Apply the static Host and Guest CPU split.
 *
 * Call once after every vCPU has resolved its logical CPU and before any vCPU
 * is reset or entered. The timer CPU keeps the Host timer interrupt live
 * while it runs a Guest; other Guest CPUs may hand their Host timer deadline
 * to it. Enabled Host SPIs that target a Guest CPU are routed to the timer
 * CPU; passthrough SPIs and Host SPIs already on a Host CPU keep their route.
 *
 * @param online Bitmap of logical CPUs with a resolved physical identity.
 * @param guest_mask Bitmap of logical CPUs assigned to Guest vCPUs.
 * @param timer_cpu Lowest-numbered online Host CPU, or 0 without Host CPUs.
 *
 * @retval 0 The policy was applied.
 * @retval -EINVAL @p timer_cpu is offline or a Guest CPU while Host CPUs
 *         exist, or @p guest_mask names an offline CPU.
 * @retval -ENOENT The physical identity of @p timer_cpu is unknown.
 */
int zvisor_arch_cpu_policy_init(uint32_t online, uint32_t guest_mask, unsigned int timer_cpu);

/**
 * @brief Validate a Guest entry point and available entry bytes.
 *
 * @param entry_gpa Guest physical entry address.
 * @param available Number of bytes available at the entry.
 *
 * @retval 0 The entry is valid.
 * @retval -EINVAL The entry is not valid for this architecture.
 */
int zvisor_arch_vcpu_entry_validate(uint64_t entry_gpa, uint64_t available);

/**
 * @brief Copy a Guest payload into Host physical memory.
 *
 * @param destination_hpa Destination Host physical address.
 * @param source Source buffer.
 * @param size Number of bytes.
 *
 * @retval 0 Copy succeeded.
 * @retval -EINVAL @p source is NULL or @p size is zero.
 * @retval -ERANGE The destination range cannot be represented.
 */
int zvisor_arch_payload_copy(uint64_t destination_hpa, const void *source, size_t size);

/**
 * @brief Clear a private RAM range.
 *
 * @param destination_hpa First Host physical address of the range.
 * @param size Number of bytes to clear.
 *
 * @retval 0 The range was cleared.
 * @retval -EINVAL @p size is zero.
 * @retval -ERANGE The destination range cannot be represented.
 */
int zvisor_arch_ram_clear(uint64_t destination_hpa, size_t size);

/** @} */

/**
 * @name Architecture VM Lifecycle Hooks
 * @{
 */

/**
 * @brief Build and commit the complete second-stage memory mapping set.
 *
 * Directly backed regions are mapped. Emulated MMIO regions remain unmapped
 * and are handled by the MMIO dispatcher.
 *
 * @param vm VM being created.
 * @param regions Region descriptors.
 * @param count Number of regions.
 *
 * @retval 0 Second-stage mapping is complete.
 * @retval -EINVAL Invalid arguments or a malformed region.
 * @retval -EALREADY Second-stage mapping is already established.
 * @retval -ERANGE The VM identifier or a region address is out of range.
 * @retval -EEXIST A region overlaps an existing mapping.
 * @retval -ENOSPC The Stage-2 table capacity is exhausted.
 * @retval -ENOTSUP The CPU is not executing at EL2.
 */
int zvisor_arch_vm_map(const struct zvisor_vm *vm,
		       const struct zvisor_vaddr_region *regions,
		       size_t count);

/**
 * @brief Initialize non-mapping architecture state for a VM.
 *
 * @param vm VM being created.
 *
 * @retval 0 Architecture state is ready.
 * @retval -EINVAL Invalid VM configuration or Stage-2 state.
 * @retval -ENOSPC A virtual interrupt slot is unavailable.
 * @retval -EBUSY A physical interrupt route is already owned.
 * @retval -EALREADY The physical interrupt route is already registered.
 * @retval -ENOTSUP The CPU interface or backend feature is unavailable.
 */
int zvisor_arch_vm_create(const struct zvisor_vm *vm);

/**
 * @brief Stop architecture activity for a VM within a deadline.
 *
 * The core provides a weak fallback to zvisor_arch_vm_stop() for test backends
 * without asynchronous waits. Production backends waiting on interrupts or
 * timers must implement this function.
 *
 * @param vm VM to stop.
 * @param deadline Timepoint by which in-flight IRQ routes must quiesce.
 *
 * @retval 0 Stop succeeded.
 * @retval -EINVAL The VM or its Stage-2 state is invalid.
 * @retval -ETIMEDOUT A route or timer callback did not quiesce before the deadline.
 */
int zvisor_arch_vm_stop_timeout(const struct zvisor_vm *vm,
				k_timepoint_t deadline);

/**
 * @brief Stop architecture activity for a VM.
 *
 * @param vm VM to stop.
 *
 * @retval 0 Stop succeeded.
 * @retval -EINVAL The VM or its Stage-2 state is invalid.
 * @retval -ETIMEDOUT A timer callback did not quiesce before the deadline.
 */
int zvisor_arch_vm_stop(const struct zvisor_vm *vm);

/**
 * @brief Wake architecture waiters blocked on VM state after a stop request.
 *
 * Call from thread context after publishing a VM or vCPU stop request and
 * releasing the VM data spinlock.
 *
 * @param vm Target VM.
 */
#if defined(CONFIG_ZVISOR_ARM64)
void zvisor_arch_vm_stop_notify(const struct zvisor_vm *vm);
#else
static inline void zvisor_arch_vm_stop_notify(const struct zvisor_vm *vm)
{
	ARG_UNUSED(vm);
}
#endif

/**
 * @brief Reset architecture state while retaining the second-stage mapping.
 *
 * @param vm VM to reset.
 *
 * @retval 0 Reset succeeded.
 * @retval -EINVAL The VM or its Stage-2 state is invalid.
 * @retval -EBUSY A virtual CPU is still resident.
 * @retval -ETIMEDOUT A timer callback did not quiesce before the deadline.
 */
int zvisor_arch_vm_reset(const struct zvisor_vm *vm);

/**
 * @brief Release all architecture state for a VM.
 *
 * @param vm VM to destroy.
 *
 * @retval 0 Resources were released.
 * @retval -EBUSY A virtual CPU or GIC interface is still resident.
 */
int zvisor_arch_vm_destroy(const struct zvisor_vm *vm);

/**
 * @brief Request that the architecture resample the VM's emulated IRQ levels.
 *
 * Call after changing device state and before waking vCPUs. May be called
 * from interrupt context.
 *
 * @param vm Target VM.
 */
#if defined(CONFIG_ZVISOR_ARM64)
void zvisor_arch_vm_dev_irq_notify(const struct zvisor_vm *vm);
#else
static inline void zvisor_arch_vm_dev_irq_notify(const struct zvisor_vm *vm)
{
	ARG_UNUSED(vm);
}
#endif

/** @} */

/**
 * @name Architecture vCPU Lifecycle and Execution Hooks
 * @{
 */

/**
 * @brief Initialize architecture state embedded in a vCPU.
 *
 * @param vcpu vCPU to initialize.
 */
void zvisor_arch_vcpu_init(const struct zvisor_vcpu *vcpu);

/**
 * @brief Prepare a vCPU's architecture context for entry.
 *
 * @p boot->args[] carries architecture-defined initial Guest boot arguments.
 *
 * @param vcpu Target vCPU.
 * @param boot Entry point and initial arguments.
 *
 * @retval 0 Context setup succeeded.
 * @retval -EINVAL @p vcpu or @p boot is NULL or the Stage-2 mapping is incomplete.
 * @retval -ERANGE The logical CPU index cannot be represented.
 * @retval -EBUSY The virtual CPU interface is still resident.
 * @retval -ENOTSUP The CPU interface backend is unavailable.
 */
int zvisor_arch_vcpu_reset(const struct zvisor_vcpu *vcpu,
			   const struct zvisor_vcpu_boot *boot);

/**
 * @brief Enter the Guest and return on the next exit.
 *
 * @param vcpu vCPU to run.
 * @param[out] reason Destination for the exit reason.
 *
 * @retval 0 The Guest returned normally.
 * @retval -EINVAL @p vcpu or @p reason is NULL or the Stage-2 mapping is incomplete.
 * @retval -ENOTSUP The CPU interface backend is unavailable.
 * @retval -ERANGE An immediate or PC value overflows.
 * @retval -EWOULDBLOCK Entry was attempted from interrupt context.
 * @retval -EXDEV The vCPU thread is not running on its assigned CPU.
 */
int zvisor_arch_vcpu_run(const struct zvisor_vcpu *vcpu,
			 enum zvisor_exit_reason *reason);

/** @} */

/**
 * @name Core-to-Architecture State Accessors
 * @{
 */

/**
 * @brief Return the architecture-private VM state pointer.
 *
 * @p vm must be a valid, initialized VM object with non-NULL mutable data.
 * Once bound by zvisor_vm_arch_data_set(), the returned pointer remains
 * immutable for the lifetime of the VM object.
 *
 * @param vm Target VM.
 *
 * @return Previously stored pointer, or NULL if not yet bound.
 */
struct zvisor_vm_arch *zvisor_vm_arch_data_get(const struct zvisor_vm *vm);

/**
 * @brief Bind the architecture-private VM state pointer.
 *
 * @p vm must be a valid, initialized VM object with non-NULL mutable data,
 * and @p arch must be a non-NULL pointer whose backing storage outlives
 * @p vm. Intended for single-bind use during lifecycle-serialized
 * initialization; once bound, the pointer is immutable and may not be
 * overwritten with a different pointer or cleared.
 *
 * @param vm Target VM.
 * @param arch Non-NULL architecture-private VM state pointer.
 */
void zvisor_vm_arch_data_set(const struct zvisor_vm *vm,
			     struct zvisor_vm_arch *arch);

/**
 * @brief Return the architecture-private vCPU state pointer.
 *
 * @p vcpu must be a valid, initialized vCPU object with non-NULL mutable data.
 * Once bound by zvisor_vcpu_arch_data_set(), the returned pointer remains
 * immutable for the lifetime of the vCPU object.
 *
 * @param vcpu Target vCPU.
 *
 * @return Previously stored pointer, or NULL if not yet bound.
 */
struct zvisor_vcpu_arch *zvisor_vcpu_arch_data_get(const struct zvisor_vcpu *vcpu);

/**
 * @brief Bind the architecture-private vCPU state pointer.
 *
 * @p vcpu must be a valid, initialized vCPU object with non-NULL mutable data,
 * and @p arch must be a non-NULL pointer whose backing storage outlives
 * @p vcpu. Intended for single-bind use during lifecycle-serialized
 * initialization; once bound, the pointer is immutable and may not be
 * overwritten with a different pointer or cleared.
 *
 * @param vcpu Target vCPU.
 * @param arch Non-NULL architecture-private vCPU state pointer.
 */
void zvisor_vcpu_arch_data_set(const struct zvisor_vcpu *vcpu,
			       struct zvisor_vcpu_arch *arch);

/**
 * @brief Return the resolved Zephyr logical CPU index of a vCPU.
 *
 * @p vcpu must be a valid, initialized vCPU object with non-NULL mutable data.
 * Returns ZVISOR_LCPU_NONE until physical-to-logical CPU assignment is
 * resolved during VM creation. Once VM creation completes, the resolved index
 * is immutable and safe to read without additional locking.
 *
 * @param vcpu Target vCPU.
 *
 * @return Resolved logical CPU index, or ZVISOR_LCPU_NONE if unresolved.
 */
unsigned int zvisor_vcpu_lcpu_get(const struct zvisor_vcpu *vcpu);

/** @} */

/**
 * @name Core-to-Architecture Execution Queries and Admission
 * @{
 */

/**
 * @brief Return whether a Host stop was requested for the vCPU.
 *
 * Returns a point-in-time snapshot; concurrent lifecycle transitions may
 * change the underlying stop state immediately after this call returns.
 *
 * @param vcpu Target vCPU.
 *
 * @retval true A Host stop was requested when sampled.
 * @retval false No stop request was pending when sampled.
 */
bool zvisor_arch_vcpu_stop_requested(const struct zvisor_vcpu *vcpu);

/**
 * @brief Return whether the VM and vCPU permit Guest entry.
 *
 * Returns a point-in-time snapshot; concurrent lifecycle, stop, or
 * fault transitions may change admissibility immediately after this call
 * returns.
 *
 * @param vcpu Target vCPU.
 *
 * @retval true Guest entry was permitted when sampled.
 * @retval false Guest entry was blocked by VM or vCPU state when sampled.
 */
bool zvisor_arch_vcpu_entry_allowed(const struct zvisor_vcpu *vcpu);

/**
 * @brief Consume a pending scheduler IPI for one vCPU.
 *
 * Must be called on @p vcpu's execution path while its vCPU thread is alive
 * (for example, with local IRQs masked immediately before Guest entry) to
 * observe and clear pending cross-CPU wake events.
 *
 * @param vcpu Target vCPU.
 *
 * @retval true A pending scheduler IPI was observed and cleared.
 * @retval false No scheduler IPI was pending.
 */
bool zvisor_arch_vcpu_ipi_clear(const struct zvisor_vcpu *vcpu);

/**
 * @brief Begin an admitted asynchronous operation on a VM.
 *
 * Prevents lifecycle teardown or reset from completing until the matching
 * zvisor_vm_operation_end() call returns. Every call that returns true must
 * be paired exactly once with zvisor_vm_operation_end() on the same @p vm.
 * Callers must not wait for VM drain or stop while holding an admitted
 * operation, as doing so will deadlock lifecycle quiescence.
 *
 * @param vm Target VM.
 *
 * @retval true Operation was admitted.
 * @retval false The VM is not accepting operations.
 */
bool zvisor_vm_operation_begin(const struct zvisor_vm *vm);

/**
 * @brief Complete an admitted asynchronous operation on a VM.
 *
 * Must be called exactly once for each prior zvisor_vm_operation_begin() on
 * the same @p vm that returned true. All accesses to VM runtime state must
 * complete before calling this function.
 *
 * @param vm Target VM.
 */
void zvisor_vm_operation_end(const struct zvisor_vm *vm);

/** @} */

/**
 * @name Lock-Consistent vCPU Status Scanning
 * @{
 */

/** Point-in-time snapshot of one vCPU's and its owning VM's runtime status. */
struct zvisor_vcpu_status {
	/** True when the vCPU is online (RUNNING). */
	bool online;
	/** True when a power-on preparation is in progress. */
	bool starting;
	/** True when the owning VM is in the RUNNING state. */
	bool vm_running;
	/** True when a Host stop request is pending on the owning VM. */
	bool vm_stopping;
	/** True when a fault is latched on the owning VM. */
	bool vm_fault_pending;
};

/**
 * @brief Callback invoked while scanning a VM's vCPU status under the VM lock.
 *
 * @param vcpu Current vCPU.
 * @param status Lock-consistent status snapshot for @p vcpu.
 * @param user_data Opaque argument passed to zvisor_vm_vcpu_status_foreach().
 *
 * @retval true Continue scanning remaining vCPUs.
 * @retval false Stop scanning early.
 */
typedef bool (*zvisor_vcpu_status_cb_t)(const struct zvisor_vcpu *vcpu,
					const struct zvisor_vcpu_status *status,
					void *user_data);

/**
 * @brief Scan every vCPU of a VM with a lock-consistent status snapshot.
 *
 * Invokes @p cb for each vCPU while holding the owning VM's spinlock so
 * multi-vCPU aggregation observes a consistent state. Stops early without
 * error when @p cb returns false.
 *
 * @param vm Target VM.
 * @param cb Callback invoked for each vCPU under the VM lock.
 * @param user_data Opaque argument passed to @p cb.
 *
 * @retval 0 Scan completed (or stopped early by @p cb returning false).
 * @retval -EINVAL @p vm or @p cb is NULL.
 */
int zvisor_vm_vcpu_status_foreach(const struct zvisor_vm *vm,
				  zvisor_vcpu_status_cb_t cb,
				  void *user_data);

/** @} */

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_ARCH_H_ */
