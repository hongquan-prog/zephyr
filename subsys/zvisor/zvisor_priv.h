/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Internal ZVisor core subsystem interfaces.
 */

#ifndef ZEPHYR_SUBSYS_ZVISOR_ZVISOR_PRIV_H_
#define ZEPHYR_SUBSYS_ZVISOR_ZVISOR_PRIV_H_

#include <zephyr/sys/util.h>
#include <zephyr/zvisor/internal/arch.h>
#include <zephyr/zvisor/internal/vaddr.h>
#include <zephyr/zvisor/internal/vcpu.h>
#include <zephyr/zvisor/internal/vdev.h>
#include <zephyr/zvisor/internal/vm.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

/**
 * @name VM Registration and State Management
 * @{
 */

/** Sentinel state for a VM that has not been prepared or published. */
#define ZVISOR_VM_STATE_UNSET ((enum zvisor_vm_state)0)

/**
 * @brief Return whether the static VM set is accessible to the current caller.
 *
 * Accessible once system initialization has published the VM set, or to the
 * boot thread during system initialization.
 *
 * @retval true The caller may access static VM descriptors.
 * @retval false Static VM descriptors are not yet accessible.
 */
bool zvisor_vms_accessible(void);

/** Return whether the Host has released vCPU threads for Guest entry. */
bool zvisor_guest_entry_released(void);

/** Release vCPU threads waiting for the Host to allow Guest entry. */
void zvisor_vcpu_threads_boot_complete(void);

/**
 * @brief Prepare one VM before publishing the static VM set.
 *
 * Resolves virtual device backends, validates the embedded payload,
 * initializes per-VM synchronization primitives and vCPU state, and resolves
 * physical CPU assignments.
 *
 * @param vm VM to prepare.
 *
 * @retval 0 The VM is prepared in @ref ZVISOR_VM_DEFINED.
 * @retval -EINVAL @p vm is NULL or has invalid device or payload metadata.
 * @retval -EBUSY @p vm is already published in a live state.
 * @retval -ENODEV A declared virtual device has no registered backend.
 * @retval -ERANGE Payload bounds overflow or a CPU identity is out of range.
 * @retval -EACCES The boot entry is outside executable private RAM.
 * @retval -ENOENT A configured vCPU physical CPU is unavailable.
 */
int zvisor_vm_prepare(const struct zvisor_vm *vm);

/**
 * @brief Publish a new lifecycle state for a VM.
 *
 * Clears stop request latches, clears any latched fault when entering
 * @ref ZVISOR_VM_READY or @ref ZVISOR_VM_DEFINED, and posts the fault event
 * when entering @ref ZVISOR_VM_FAULTED.
 *
 * @param vm Target VM.
 * @param state New lifecycle state to publish.
 */
void zvisor_vm_state_set(const struct zvisor_vm *vm, enum zvisor_vm_state state);

/**
 * @brief Return the number of VM operations currently admitted.
 *
 * @param vm Target VM.
 *
 * @return Current admitted operation reference count.
 */
uint32_t zvisor_vm_active_ops(const struct zvisor_vm *vm);

/** @} */

/**
 * @name VM Fault Handling
 * @{
 */

/**
 * @brief Complete a latched fault once the reporting vCPU has parked.
 *
 * The current lifecycle owner handles quiescence if the control mutex is busy.
 *
 * @param vm Target VM.
 * @param deadline Deadline for quiescing the VM.
 */
void zvisor_vm_fault_try_finish(const struct zvisor_vm *vm, k_timepoint_t deadline);

/**
 * @brief Latch a fault and stop request on a running VM without blocking.
 *
 * Closes operation admission and signals @ref zvisor_vm_data::fault_event so
 * waiters observe the fault immediately.
 *
 * @param vm Target VM.
 *
 * @retval true A new fault was latched on a @ref ZVISOR_VM_RUNNING VM.
 * @retval false @p vm is NULL, not running, or already has a latched fault.
 */
bool zvisor_vm_fault_request(const struct zvisor_vm *vm);

/**
 * @brief Quiesce a fault-latched VM and publish @ref ZVISOR_VM_FAULTED.
 *
 * Uses @kconfig{CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS} as the quiescence timeout.
 * Caller must hold the VM's control mutex.
 *
 * @param vm Target VM.
 *
 * @retval 0 Quiescence completed or no pending fault remained.
 * @retval -ETIMEDOUT Active operations, vCPU threads, or backend hooks did not quiesce.
 * @retval <0 Negative errno returned by vCPU thread or architecture stop.
 */
int zvisor_vm_fault_finish(const struct zvisor_vm *vm);

/**
 * @brief Request an asynchronous Guest-initiated VM power transition.
 *
 * Closes operation admission and requests every vCPU thread to stop. The
 * boot vCPU thread completes the transition after acknowledging its stop.
 *
 * @param vm Target VM.
 * @param action Requested power transition (@ref ZVISOR_VM_POWER_OFF or
 *        @ref ZVISOR_VM_POWER_RESET).
 *
 * @retval true A new power action was latched.
 * @retval false @p vm is invalid, not running, already stopping/faulted, or
 *         already has a pending power action.
 */
bool zvisor_vm_power_request(const struct zvisor_vm *vm,
			     enum zvisor_vm_power_action action);

/**
 * @brief Process a pending power request from the parked boot vCPU thread.
 *
 * @param vm VM owned by the calling boot vCPU.
 *
 * @retval true The request was handled or no request remains.
 * @retval false Retry when the lifecycle owner wakes the boot vCPU.
 */
bool zvisor_vm_power_finish(const struct zvisor_vm *vm);

/** @} */

/**
 * @name Guest Payload and Private RAM
 * @{
 */

/**
 * @brief Copy callback used by zvisor_payload_load().
 *
 * @param destination_hpa Destination Host physical address.
 * @param source Pointer to payload bytes in Host memory.
 * @param size Number of bytes to copy.
 *
 * @retval 0 Copy succeeded.
 * @retval <0 Negative errno on copy failure.
 */
typedef int (*zvisor_payload_copy_t)(uint64_t destination_hpa,
				     const void *source, size_t size);

/**
 * @brief Compute the byte size of an embedded Guest payload.
 *
 * @param payload Payload bounds descriptor.
 * @param[out] size Destination for the computed byte length.
 *
 * @retval 0 @p size was populated.
 * @retval -EINVAL @p payload, @p size, or either payload bound is NULL.
 * @retval -ERANGE Payload bounds are empty, inverted, or exceed SIZE_MAX.
 */
int zvisor_payload_size(const struct zvisor_payload *payload, size_t *size);

/**
 * @brief Validate a VM's embedded payload placement and boot entry point.
 *
 * Verifies that the payload fits inside non-shareable private RAM and that
 * the boot entry lies in executable private RAM and passes architecture checks.
 *
 * @param vm VM to validate.
 *
 * @retval 0 Payload placement and boot entry are valid.
 * @retval -EINVAL @p vm is NULL or the payload does not fit in private RAM.
 * @retval -ERANGE Payload bounds are empty or invalid.
 * @retval -EACCES Boot entry is unmapped, non-executable, shareable, or misaligned.
 */
int zvisor_payload_validate(const struct zvisor_vm *vm);

/**
 * @brief Copy a VM's embedded Guest payload into its private RAM.
 *
 * @param vm Target VM.
 * @param copy Copy callback transferring bytes to Host physical memory.
 *
 * @retval 0 Payload was copied successfully.
 * @retval -EINVAL @p vm or @p copy is NULL, or payload bounds are NULL.
 * @retval -ERANGE Payload bounds are empty or inverted.
 * @retval -EACCES Payload target lies outside private RAM or overflows HPA.
 * @retval -EIO @p copy returned a positive status.
 * @retval <0 Negative errno returned by @p copy.
 */
int zvisor_payload_load(const struct zvisor_vm *vm, zvisor_payload_copy_t copy);

/**
 * @brief Zero every non-shareable private RAM region of a VM.
 *
 * @param vm Target VM.
 *
 * @retval 0 All private RAM regions were cleared.
 * @retval -EINVAL @p vm is NULL or a region has no valid Host backing.
 * @retval -ERANGE A Host physical range cannot be represented.
 * @retval -ENOTSUP A region has no direct physical backing.
 */
int zvisor_private_ram_clear(const struct zvisor_vm *vm);

/** @} */

/**
 * @name vCPU Execution and Lifecycle
 * @{
 */

/**
 * @brief Return whether a Host stop request is latched on a vCPU.
 *
 * @param vcpu vCPU to query; must belong to an initialized VM.
 *
 * @retval true A stop request is pending on @p vcpu.
 * @retval false No stop request is pending on @p vcpu.
 */
static inline bool zvisor_vcpu_is_stopping(const struct zvisor_vcpu *vcpu)
{
	struct zvisor_vm_data *vm_data = vcpu->vm->data;
	k_spinlock_key_t key = k_spin_lock(&vm_data->lock);
	bool stopping = vcpu->data->stop_requested;

	k_spin_unlock(&vm_data->lock, key);
	return stopping;
}

/**
 * @brief Initialize core and architecture state for one vCPU.
 *
 * Resets logical CPU assignment, core flags, and lifecycle state to
 * @ref ZVISOR_VCPU_OFFLINE, then invokes zvisor_arch_vcpu_init().
 *
 * @param vcpu vCPU to initialize.
 */
void zvisor_vcpu_init(const struct zvisor_vcpu *vcpu);

/**
 * @brief Reset core runtime state of one vCPU back to @ref ZVISOR_VCPU_OFFLINE.
 *
 * Clears boot parameters and execution, starting, and stop flags under the
 * owning VM lock.
 *
 * @param vcpu vCPU to reset.
 */
void zvisor_vcpu_reset(const struct zvisor_vcpu *vcpu);

/**
 * @brief Admit and execute one Guest run slice on a vCPU.
 *
 * Validates VM and vCPU admission, marks the vCPU as executing, invokes
 * zvisor_arch_vcpu_run(), and updates vCPU power state on
 * @ref ZVISOR_EXIT_CPU_OFF.
 *
 * @param vcpu vCPU to execute.
 * @param[out] reason Destination for the Guest exit reason on success.
 *
 * @retval 0 Guest exited normally and @p reason was populated.
 * @retval -EINVAL @p vcpu or @p reason is NULL.
 * @retval -ECANCELED The VM or vCPU is stopping, faulted, or not running.
 * @retval -EBUSY @p vcpu is already executing.
 * @retval -EAGAIN @p vcpu is offline or starting.
 * @retval <0 Negative errno returned by zvisor_arch_vcpu_run().
 */
int zvisor_vcpu_run(const struct zvisor_vcpu *vcpu, enum zvisor_exit_reason *reason);

/**
 * @brief Latch a stop request on one vCPU.
 *
 * @param vcpu Target vCPU.
 */
void zvisor_vcpu_stop_request(const struct zvisor_vcpu *vcpu);

/**
 * @brief Mark a vCPU as stopping when its backing thread exits.
 *
 * @param vcpu Exiting vCPU.
 */
void zvisor_vcpu_thread_exit(const struct zvisor_vcpu *vcpu);

/** @} */

/**
 * @name vCPU Thread Set Control
 * @{
 */

/**
 * @brief Create backing Zephyr threads for every vCPU of a VM.
 *
 * Rolls back and destroys any already created threads on failure.
 *
 * @param vm Target VM.
 *
 * @retval 0 All vCPU threads were created.
 * @retval <0 Negative errno returned by zvisor_vcpu_thread_create().
 */
int zvisor_vcpu_threads_create(const struct zvisor_vm *vm);

/**
 * @brief Create backing threads for any vCPUs of a VM that currently lack one.
 *
 * Used during recovery or reset when an earlier fault or teardown removed
 * individual thread wrappers.
 *
 * @param vm Target VM.
 *
 * @retval 0 Every vCPU of @p vm has a live thread wrapper.
 * @retval <0 Negative errno returned by zvisor_vcpu_thread_create().
 */
int zvisor_vcpu_threads_ensure(const struct zvisor_vm *vm);

/**
 * @brief Prepare and start every vCPU thread of a VM.
 *
 * Resets the boot vCPU architecture context, publishes @ref ZVISOR_VM_RUNNING,
 * and starts all vCPU thread wrappers.
 *
 * @param vm Target VM.
 *
 * @retval 0 All vCPU threads started and the VM is @ref ZVISOR_VM_RUNNING.
 * @retval -EINVAL A vCPU has an unavailable CPU or missing thread wrapper.
 * @retval -EALREADY The VM is not in READY, STOPPED, or RUNNING state.
 * @retval -EBUSY A vCPU is still active or stopping.
 * @retval <0 Negative errno from architecture reset or thread start.
 */
int zvisor_vcpu_threads_start(const struct zvisor_vm *vm);

/**
 * @brief Latch a stop request for every vCPU of a VM and wake their threads.
 *
 * @param vm Target VM.
 */
void zvisor_vcpu_threads_stop_request(const struct zvisor_vm *vm);

/**
 * @brief Request every vCPU thread of a VM to stop and wait until all park.
 *
 * Skips waiting on the calling thread when invoked from a vCPU thread itself.
 *
 * @param vm Target VM.
 * @param timeout Maximum time to wait for all threads to park.
 *
 * @retval 0 Every other vCPU thread parked before the deadline.
 * @retval -ETIMEDOUT At least one vCPU thread did not park in time.
 * @retval <0 Negative errno returned by zvisor_vcpu_thread_stop().
 */
int zvisor_vcpu_threads_stop(const struct zvisor_vm *vm, k_timeout_t timeout);

/**
 * @brief Destroy and join every vCPU thread owned by a VM.
 *
 * Attempts to destroy every thread even if one fails and returns the first
 * error encountered.
 *
 * @param vm Target VM.
 *
 * @retval 0 All vCPU threads were destroyed.
 * @retval <0 First negative errno returned by zvisor_vcpu_thread_destroy().
 */
int zvisor_vcpu_threads_destroy(const struct zvisor_vm *vm);

/** @} */

/**
 * @name Virtual Device Lifecycle
 * @{
 */

/**
 * @brief Create backend instances for every virtual device owned by a VM.
 *
 * Destroys any already created device instances if creation fails.
 *
 * @param vm Target VM.
 *
 * @retval 0 All virtual device instances were created.
 * @retval -EINVAL A virtual device has no resolved backend API.
 * @retval <0 Negative errno returned by zvisor_vdev_api::create.
 */
int zvisor_vdev_create_all(const struct zvisor_vm *vm);

/**
 * @brief Reset every instantiated virtual device owned by a VM.
 *
 * @param vm Target VM.
 */
void zvisor_vdev_reset_all(const struct zvisor_vm *vm);

/**
 * @brief Destroy every virtual device instance owned by a VM in reverse order.
 *
 * @param vm Target VM.
 */
void zvisor_vdev_destroy_all(const struct zvisor_vm *vm);

/** @} */

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SUBSYS_ZVISOR_ZVISOR_PRIV_H_ */
