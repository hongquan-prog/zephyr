/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Internal ZVisor vCPU thread wrapper interface.
 */

#ifndef ZEPHYR_SUBSYS_ZVISOR_VCPU_THREAD_H_
#define ZEPHYR_SUBSYS_ZVISOR_VCPU_THREAD_H_

#include <zephyr/kernel.h>

#include <zephyr/zvisor/internal/vcpu.h>

#include "zvisor_priv.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

/**
 * @name Thread Events and State
 * @{
 */

/** Events used to drive one vCPU thread. */
enum zvisor_vcpu_thread_event {
	/** Start or restart the thread after it parked. */
	ZVISOR_VCPU_THREAD_EVENT_RUN = BIT(0),
	/** Guest execution state may have changed. */
	ZVISOR_VCPU_THREAD_EVENT_WAKE = BIT(1),
	/** A stop request was published. */
	ZVISOR_VCPU_THREAD_EVENT_STOP = BIT(2),
	/** The thread reached the park point and stopped Guest execution. */
	ZVISOR_VCPU_THREAD_EVENT_STOP_ACK = BIT(3),
	/** The thread must leave the park loop and exit. */
	ZVISOR_VCPU_THREAD_EVENT_DESTROY = BIT(4),
};

/** Lifecycle state of the thread wrapper. */
enum zvisor_vcpu_thread_state {
	/** The wrapper exists; the kernel thread has not been started. */
	ZVISOR_VCPU_THREAD_CREATED,
	/** The wrapper is ready for its next start. */
	ZVISOR_VCPU_THREAD_PREPARED,
	/** The thread executes the Guest run loop. */
	ZVISOR_VCPU_THREAD_RUNNING,
	/** The thread acknowledged a stop and waits for the next run. */
	ZVISOR_VCPU_THREAD_PARKED,
	/** The thread left its park loop and must be joined. */
	ZVISOR_VCPU_THREAD_DESTROYED,
};

/** Private execution object of one vCPU; owns the Zephyr thread. */
struct zvisor_vcpu_thread {
	/** Underlying Zephyr kernel thread object. */
	struct k_thread kernel;
	/** Dedicated stack buffer backing @ref kernel. */
	k_thread_stack_t *stack;
	/** Owning vCPU descriptor bound to this wrapper. */
	const struct zvisor_vcpu *owner;
	/** Drives every run, wake and stop transition. */
	struct k_event events;
	/** Current lifecycle state from @ref zvisor_vcpu_thread_state. */
	atomic_t state;
	/** True after k_thread_start() was called and before it exits. */
	bool kernel_started;
	/** True while a non-section test VM owns this slot during creation. */
	bool reserved;
	/** True while the vCPU thread blocks waiting for a Guest wake. */
	atomic_t waiting;
	/** Generation counter incremented on each start cycle. */
	atomic_t run_seq;
	/** Generation counter incremented on each stop request. */
	atomic_t stop_req_seq;
	/** Highest stop generation acknowledged when parking. */
	atomic_t stop_ack_seq;
	/** Zephyr thread priority assigned to @ref kernel. */
	int priority;
};

/** @} */

/**
 * @name Thread Inspection and Notification
 * @{
 */

/**
 * @brief Return the live thread wrapper of a vCPU.
 *
 * @param vcpu vCPU to query.
 *
 * @return Live thread wrapper, or NULL when none exists.
 */
struct zvisor_vcpu_thread *zvisor_vcpu_thread_get(const struct zvisor_vcpu *vcpu);

/**
 * @brief Return the current lifecycle state of a thread wrapper.
 *
 * @param thread Thread wrapper to query.
 *
 * @return Current state from @ref zvisor_vcpu_thread_state.
 */
enum zvisor_vcpu_thread_state zvisor_vcpu_thread_state_get(const struct zvisor_vcpu_thread *thread);

/**
 * @brief Return whether a Host stop was requested for a thread wrapper's vCPU.
 *
 * @param thread Thread wrapper to query.
 *
 * @retval true The owning vCPU has a pending stop request.
 * @retval false No stop request is pending or @p thread has no owner.
 */
static inline bool zvisor_vcpu_thread_stop_requested(const struct zvisor_vcpu_thread *thread)
{
	return thread->owner != NULL &&
	       zvisor_arch_vcpu_stop_requested(thread->owner);
}

/**
 * @brief Return whether the vCPU thread is waiting for a Guest wake event.
 *
 * @param thread Thread wrapper to query.
 *
 * @retval true The thread is currently blocked in its Guest wait state.
 * @retval false The thread is not waiting or @p thread is NULL.
 */
static inline bool zvisor_vcpu_thread_is_waiting(const struct zvisor_vcpu_thread *thread)
{
	return thread != NULL && atomic_get(&thread->waiting) != 0;
}

/**
 * @brief Return whether a wake event is pending observation by the thread.
 *
 * @param thread Thread wrapper to query.
 *
 * @retval true @ref ZVISOR_VCPU_THREAD_EVENT_WAKE is set on @p thread.
 * @retval false No wake event is pending or @p thread is NULL.
 */
static inline bool zvisor_vcpu_thread_ipi_pending(const struct zvisor_vcpu_thread *thread)
{
	return thread != NULL &&
	       k_event_test((struct k_event *)&thread->events,
			    (uint32_t)ZVISOR_VCPU_THREAD_EVENT_WAKE) != 0U;
}

/**
 * @brief Wake the Zephyr thread from any hold wait.
 *
 * Posts @ref ZVISOR_VCPU_THREAD_EVENT_WAKE and sends a directed reschedule IPI
 * when the owning vCPU runs on another CPU. Safe from thread or ISR context.
 *
 * @param thread Target thread wrapper; ignored when NULL.
 */
void zvisor_vcpu_thread_signal(struct zvisor_vcpu_thread *thread);

/** @} */

/**
 * @name Thread Lifecycle Control
 * @{
 */

/**
 * @brief Create the Zephyr thread wrapper of one statically described vCPU.
 *
 * @param vm Owning VM.
 * @param config Immutable configuration of the target vCPU.
 * @param[out] thread Destination for the allocated thread wrapper on success.
 *
 * @retval 0 The thread wrapper is ready.
 * @retval -EEXIST This VM and vCPU id already has a live thread wrapper.
 * @retval -EAGAIN The VM is not ready.
 * @retval -EINVAL The configuration or the CPU assignment is invalid.
 * @retval -ENOMEM The fixed thread resources are exhausted.
 */
int zvisor_vcpu_thread_create(const struct zvisor_vm *vm,
			      const struct zvisor_vcpu_config *config,
			      struct zvisor_vcpu_thread **thread);

/**
 * @brief Prepare a wrapper for the next run without publishing RUNNING or waking it.
 *
 * The call is a no-op while the wrapper already runs, so an active start cycle
 * keeps its stop request and its queued RUN event.
 *
 * @param thread Thread wrapper to prepare; ignored when NULL or unowned.
 */
void zvisor_vcpu_thread_prepare(struct zvisor_vcpu_thread *thread);

/**
 * @brief Allow the vCPU thread to enter the Guest when every other condition holds.
 *
 * Starts the underlying kernel thread on first run or posts
 * @ref ZVISOR_VCPU_THREAD_EVENT_RUN on subsequent restarts.
 *
 * @param thread Thread wrapper to start.
 *
 * @retval 0 The thread wrapper is running.
 * @retval -EINVAL @p thread is NULL, unowned, or already destroyed.
 */
int zvisor_vcpu_thread_start(struct zvisor_vcpu_thread *thread);

/**
 * @brief Request that the vCPU leaves the Guest and parks.
 *
 * Waits for the stop acknowledgment without joining the kernel thread.
 * zvisor_vcpu_thread_destroy() performs the join and releases the wrapper.
 * Concurrent calls must be serialized by the owning VM mutex. A vCPU thread
 * may acknowledge its own stop only after parking.
 *
 * @param thread Target thread wrapper.
 * @param timeout Maximum time to wait for the thread to park.
 *
 * @retval 0 The vCPU parked.
 * @retval -EINVAL @p thread is NULL or unowned.
 * @retval -EBUSY The caller is the target thread and has not parked.
 * @retval -ETIMEDOUT The wait timed out; the request stays pending.
 */
int zvisor_vcpu_thread_stop(struct zvisor_vcpu_thread *thread,
			    k_timeout_t timeout);

/**
 * @brief Release a stopped or never started thread wrapper.
 *
 * Joins the underlying Zephyr thread if started and returns the wrapper slot
 * to the static pool.
 *
 * @param thread Thread wrapper to destroy.
 *
 * @retval 0 The thread wrapper was joined and released.
 * @retval -EINVAL The handle is NULL, unowned, or already destroyed.
 * @retval <0 Negative errno returned by k_thread_join().
 */
int zvisor_vcpu_thread_destroy(struct zvisor_vcpu_thread *thread);

/** @} */

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SUBSYS_ZVISOR_VCPU_THREAD_H_ */
