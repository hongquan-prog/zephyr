/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ZVisor ARM64 backend state and Guest exit handling.
 */

#ifndef ZEPHYR_ARCH_ARM64_CORE_ZVISOR_ARM64_H_
#define ZEPHYR_ARCH_ARM64_CORE_ZVISOR_ARM64_H_

#include <stdint.h>

#include <zephyr/arch/arm64/zvisor.h>

#include "stage2.h"
#include "switch.h"

#if defined(CONFIG_ZVISOR_ARM64)
#include <stdbool.h>

#include <zephyr/drivers/interrupt_controller/gicv3_virt.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/zvisor/internal/arch.h>

#include "vtimer.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

#if defined(CONFIG_ARM64_VCPU)

/**
 * @name Guest System Register Emulation
 * @{
 */

/**
 * @brief Emulate a trapped AArch64 EL1 system register access.
 *
 * Handles trapped ID registers, debug register resets, and GICv3 SGI
 * generation registers. Advances @p ctx->pc on success.
 *
 * @param[in,out] ctx Captured vCPU context from the latest exit.
 * @param gic Optional virtual GIC CPU interface binding, or NULL.
 * @param[out] wake_cpus Optional bitmask of target vCPUs to wake on SGI writes;
 *             always cleared to 0 when non-NULL.
 *
 * @retval 0 The trapped system register access was emulated.
 * @retval -EINVAL @p ctx is NULL.
 * @retval -ENOTSUP The exit is not a supported system register trap.
 * @retval -ERANGE Guest PC cannot advance without overflowing.
 */
int zvisor_arm64_sysreg_handle(struct arm64_vcpu_context *ctx,
			       const struct arm64_vcpu_gic *gic,
			       uint64_t *wake_cpus);

/** @} */

#endif /* CONFIG_ARM64_VCPU */

#if defined(CONFIG_ZVISOR_ARM64)

struct zvisor_vdev_api;
struct zvisor_vm;
struct zvisor_vcpu;

/**
 * @name ARM64 Backend State
 * @{
 */

/** Per-VM virtual GIC state and cross-vCPU synchronization. */
struct arm64_vm_vgic {
	/** vGIC distributor and redistributor state. */
	struct gicv3_virt_state state;
	/** Per-vCPU vGIC CPU interface state; owned by the backend. */
	struct gicv3_virt_cpu_state *cpus;
	/** Serializes GIC sync ownership changes and waiter wakeup. */
	struct k_mutex sync_lock;
	/** Broadcasts GIC sync state changes to waiting threads. */
	struct k_condvar sync_cond;
	/** Number of threads currently blocked waiting in gic_sync(). */
	atomic_t sync_waiters;
	/** vCPU index holding GIC sync ownership, or -1 when idle. */
	int32_t sync_owner;
	/** True when vGIC physical delivery and routes are armed. */
	bool active;
};

/** Per-VM emulated device IRQ sampling state. */
struct arm64_vm_dev_irq {
	/** Serializes device IRQ sampling and level commits between vCPUs. */
	struct k_mutex lock;
	/** Bitmask of pending resample and in-flight commit flags. */
	atomic_t flags;
	/** Cached device interrupt levels. */
	uint64_t levels;
	/** Whether at least one emulated device supplies an IRQ. */
	bool has_irqs;
};

/** ARM64 state of one ZVisor VM. */
struct zvisor_vm_arch {
	/** Stage-2 translation context. */
	struct arm64_stage2 stage2;
	/** Virtual GIC state and synchronization. */
	struct arm64_vm_vgic vgic;
	/** Emulated device interrupt levels. */
	struct arm64_vm_dev_irq dev_irq;
};

/** Per-vCPU Host timer used to wake an idle vCPU on virtual timer expiry. */
struct arm64_wake_timer {
	/** Kernel timer armed while the vCPU waits in WFI. */
	struct k_timer timer;
	/** Protects deadline, offset, armed, and stopped state. */
	struct k_spinlock lock;
	/** Absolute virtual counter deadline of the armed wake timer. */
	uint64_t deadline;
	/** Virtual timer offset captured when the timer was armed. */
	uint64_t offset;
	/** True when the wake timer is armed. */
	bool armed;
	/** True when the wake timer is stopped for quiescence or teardown. */
	bool stopped;
	/** True after timer has been initialized once for this slot. */
	bool ready;
};

/** ARM64 state of one ZVisor vCPU. */
struct zvisor_vcpu_arch {
	/** Saved EL1 and architectural vCPU context. */
	struct arm64_vcpu_context ctx;
	/** Bound virtual GIC CPU interface. */
	struct arm64_vcpu_gic gic;
	/** Virtual timer pending state. */
	struct arm64_vtimer_state vtimer;
	/** Host wake timer for Guest WFI waits. */
	struct arm64_wake_timer wake;
	/** True when the bootstrap physical timer disarm is still pending. */
	bool boot_cntp_disarm;
};

/**
 * @brief Return the ARM64 VM state associated with a ZVisor VM.
 *
 * @param vm Target VM.
 *
 * @return Architecture-private VM state pointer.
 */
struct zvisor_vm_arch *zvisor_arm64_vm_arch(const struct zvisor_vm *vm);

/**
 * @brief Return the ARM64 vCPU state associated with a ZVisor vCPU.
 *
 * @param vcpu Target vCPU.
 *
 * @return Architecture-private vCPU state pointer.
 */
struct zvisor_vcpu_arch *zvisor_arm64_vcpu_arch(const struct zvisor_vcpu *vcpu);

/** Virtual GICv3 distributor and redistributor device model. */
extern const struct zvisor_vdev_api zvisor_arm64_gicv3_api;

/** @} */

/**
 * @name Guest Exit, Trap, and Interrupt Handling
 * @{
 */

/** Result of attempting to handle one Guest MMIO trap. */
enum zvisor_arm64_mmio_result {
	/** The exit is not a trapped MMIO access. */
	ZVISOR_ARM64_MMIO_SKIPPED,
	/** The trapped MMIO access was emulated and Guest PC was advanced. */
	ZVISOR_ARM64_MMIO_HANDLED,
	/** The access targets a device that could not complete it. */
	ZVISOR_ARM64_MMIO_FAILED,
};

/**
 * @brief Route one acknowledged physical interrupt to a VM or the Host.
 *
 * The caller has already acknowledged the physical interrupt. When the
 * interrupt belongs to a VM, this function records the delivery, drops the
 * physical priority, and returns true so the generic Host ISR path must not
 * run or deactivate it.
 *
 * @param irq_id Acknowledged physical interrupt identifier.
 *
 * @retval true The interrupt belongs to a VM.
 * @retval false The interrupt remains owned by the Host.
 */
bool zvisor_arm64_irq_enter(uint32_t irq_id);

/**
 * @brief Attempt to decode and dispatch a Guest Stage-2 data abort as MMIO.
 *
 * Updates the target Guest register on read and advances Guest PC when handled.
 *
 * @param vcpu vCPU that took the Stage-2 data abort.
 *
 * @retval ZVISOR_ARM64_MMIO_HANDLED Trapped MMIO access completed.
 * @retval ZVISOR_ARM64_MMIO_SKIPPED Exit is not a valid emulated MMIO trap.
 * @retval ZVISOR_ARM64_MMIO_FAILED Target virtual device failed the access.
 */
enum zvisor_arm64_mmio_result zvisor_arm64_mmio_handle(const struct zvisor_vcpu *vcpu);

/**
 * @brief Decode an unhandled ARM64 Guest exit into a portable exit reason.
 *
 * Advances @p ctx->pc when decoding a trapped WFI or WFE instruction.
 *
 * @param[in,out] ctx Captured vCPU context from the latest exit.
 * @param mmio Result of prior MMIO handling for this exit.
 * @param[out] reason Destination for the decoded exit reason.
 *
 * @retval 0 @p reason was populated.
 * @retval -ERANGE Guest PC cannot advance after a WFI/WFE trap.
 */
int zvisor_arm64_trap_decode(struct arm64_vcpu_context *ctx,
			     enum zvisor_arm64_mmio_result mmio,
			     enum zvisor_exit_reason *reason);

/**
 * @brief Consume the one-shot Guest bootstrap physical timer disarm trap.
 *
 * Accepts a single EL1 write of ``UINT64_MAX`` to ``CNTP_CVAL_EL0`` while
 * @p pending is true, advances @p ctx->pc, and clears @p pending.
 *
 * @param[in,out] ctx Captured vCPU context from the latest exit.
 * @param[in,out] pending Flag tracking whether bootstrap disarm is still expected.
 *
 * @retval 0 The bootstrap timer disarm write was consumed.
 * @retval -EINVAL @p ctx or @p pending is NULL.
 * @retval -EALREADY Bootstrap disarm was already consumed.
 * @retval -ENOTSUP The exit is not the expected ``CNTP_CVAL_EL0`` write.
 * @retval -ERANGE Guest PC cannot advance without overflowing.
 */
int zvisor_arm64_bootstrap_timer_exit(struct arm64_vcpu_context *ctx, bool *pending);

/**
 * @brief Handle a trapped Guest HVC or SMC PSCI call.
 *
 * Advances @p ctx->pc for SMC traps and writes the PSCI return status into
 * Guest ``x0`` when execution should continue immediately.
 *
 * @param vcpu vCPU that issued the PSCI call.
 * @param[out] reason Populated with @ref ZVISOR_EXIT_CPU_OFF,
 *             @ref ZVISOR_EXIT_SYSTEM_OFF, @ref ZVISOR_EXIT_SYSTEM_RESET,
 *             @ref ZVISOR_EXIT_WAIT, or @ref ZVISOR_EXIT_IRQ when returning 1.
 *
 * @retval 0 Call completed inline; re-enter the Guest.
 * @retval 1 Call requires returning to the core run loop with @p reason.
 * @retval -ERANGE Guest PC cannot advance after an SMC trap.
 */
int zvisor_arm64_psci_handle(const struct zvisor_vcpu *vcpu,
			     enum zvisor_exit_reason *reason);

/** @} */

#endif /* CONFIG_ZVISOR_ARM64 */

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_ARCH_ARM64_CORE_ZVISOR_ARM64_H_ */
