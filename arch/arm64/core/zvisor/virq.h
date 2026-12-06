/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Internal ARM64 physical IRQ routing and vGIC delivery control.
 */

#ifndef ZEPHYR_ARCH_ARM64_CORE_ZVISOR_VIRQ_H_
#define ZEPHYR_ARCH_ARM64_CORE_ZVISOR_VIRQ_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/drivers/interrupt_controller/gicv3_virt.h>
#include <zephyr/sys/clock.h>
#include <zephyr/zvisor/internal/vm.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

/**
 * @name Virtual Interrupt Limits
 * @{
 */

/** Exclusive upper bound on routable physical SPI interrupt identifiers. */
#define ZVISOR_MAX_INTID     GICV3_VIRT_MAX_INTID

/** Number of 32-bit bitmap words needed to track routable SPIs. */
#define ZVISOR_MAX_SPI_WORDS ((ZVISOR_MAX_INTID - 32U) / 32U)

/** @} */

/**
 * @name Physical IRQ Route Management
 * @{
 */

/**
 * @brief Register a physical SPI route to a VM and initial target vCPU.
 *
 * Marks @p intid in the monotonic reservation bitmap and binds it to @p vm
 * and @p vcpu.
 *
 * @param vm Target VM owning the passthrough interrupt.
 * @param intid Physical SPI identifier (32 <= @p intid < @ref ZVISOR_MAX_INTID).
 * @param vcpu Zero-based initial target vCPU index within @p vm.
 *
 * @retval 0 Route registered.
 * @retval -EINVAL @p vm is NULL, @p intid is not a routable SPI, or @p vcpu is out of range.
 * @retval -EALREADY The identical route is already registered.
 * @retval -EBUSY @p intid is already owned by another VM or vCPU.
 */
int zvisor_irq_route_register(const struct zvisor_vm *vm, uint32_t intid,
			      uint8_t vcpu);

/**
 * @brief Update the target vCPU of an existing physical SPI route.
 *
 * Intended as a GICv3 distributor routing callback. Ignores invalid arguments
 * or routes not currently owned by the VM passed in @p user_data.
 *
 * @param intid Physical SPI identifier.
 * @param vcpu New zero-based target vCPU index.
 * @param user_data Pointer to the owning ``const struct zvisor_vm``.
 */
void zvisor_vgic_route_update(uint32_t intid, uint32_t vcpu, void *user_data);

/**
 * @brief Remove one physical SPI route if currently owned by a VM.
 *
 * @param vm Owning VM; ignored when NULL.
 * @param intid Physical SPI identifier to remove.
 */
void zvisor_irq_route_remove(const struct zvisor_vm *vm, uint32_t intid);

/**
 * @brief Remove every physical SPI route currently owned by a VM.
 *
 * @param vm Owning VM; ignored when NULL.
 */
void zvisor_irq_route_remove_all(const struct zvisor_vm *vm);

/** @} */

/**
 * @name Physical IRQ Delivery and Quiescence
 * @{
 */

/**
 * @brief Check without locking whether a physical INTID may have a VM route.
 *
 * A false result means the INTID has never been reserved and cannot be
 * claimed. The reservation bitmap is monotonic, so this is safe to call from
 * the every-interrupt entry path without taking route_lock.
 *
 * @param intid Physical interrupt identifier.
 *
 * @retval true @p intid has been reserved at least once.
 * @retval false @p intid is outside the SPI range or has never been reserved.
 */
bool zvisor_irq_route_reserved(uint32_t intid);

/**
 * @brief Claim a physical SPI route without locking and pin VM admission.
 *
 * Every successful claim must be paired with zvisor_irq_route_release().
 *
 * @param intid Physical SPI identifier.
 * @param[out] vm Destination for the owning VM handle on success.
 * @param[out] vcpu Destination for the target vCPU index on success.
 *
 * @retval true Route claimed and VM operation admitted.
 * @retval false Invalid arguments, no active route, or VM is not accepting operations.
 */
bool zvisor_irq_route_claim(uint32_t intid, const struct zvisor_vm **vm,
			    uint8_t *vcpu);

/**
 * @brief Release a previously claimed physical SPI route and VM admission.
 *
 * @param vm Owning VM returned by zvisor_irq_route_claim(); ignored when NULL.
 */
void zvisor_irq_route_release(const struct zvisor_vm *vm);

/**
 * @brief Wait indefinitely until every claimed route handler has returned.
 *
 * Routes must already be removed or delivery stopped. Closes the race between
 * IRQ entry and VM reset, stop, or destroy.
 *
 * @param vm Target VM; ignored when NULL.
 */
void zvisor_irq_route_quiesce(const struct zvisor_vm *vm);

/**
 * @brief Wait until every claimed route handler has returned, bounded in time.
 *
 * @param vm Target VM; returns 0 when NULL.
 * @param deadline Timepoint by which all claimed handlers must return.
 *
 * @retval 0 Every handler returned before @p deadline.
 * @retval -ETIMEDOUT @p deadline expired with handlers still claimed.
 */
int zvisor_irq_route_quiesce_timeout(const struct zvisor_vm *vm,
				     k_timepoint_t deadline);

/** @} */

/**
 * @name Virtual GIC Physical Delivery Control
 * @{
 */

/**
 * @brief Start physical interrupt delivery for a VM whose routes are registered.
 *
 * @param vm Target VM.
 *
 * @retval 0 Physical delivery started.
 * @retval -EINVAL @p vm is NULL.
 * @retval -ENOTSUP ARM64 ZVisor backend is disabled in this build.
 * @retval <0 Negative errno returned by gicv3_virt_start().
 */
int zvisor_vgic_start(const struct zvisor_vm *vm);

/**
 * @brief Ensure a RUNNING VM has re-armed physical delivery after a previous stop.
 *
 * @param vm Target VM.
 *
 * @retval 0 Physical delivery is active or @p vm is not RUNNING.
 * @retval -EINVAL @p vm is NULL.
 * @retval -ENOTSUP ARM64 ZVisor backend is disabled in this build.
 * @retval <0 Negative errno returned by zvisor_vgic_start().
 */
int zvisor_vgic_ensure_started(const struct zvisor_vm *vm);

/**
 * @brief Stop physical interrupt delivery while retaining static routes.
 *
 * Waits indefinitely for in-flight claimed route handlers to return.
 *
 * @param vm Target VM.
 *
 * @retval 0 Physical delivery stopped and routes quiesced.
 * @retval -EINVAL @p vm is NULL.
 * @retval <0 Negative errno returned by gicv3_virt_stop().
 */
int zvisor_vgic_stop(const struct zvisor_vm *vm);

/**
 * @brief Stop physical interrupt delivery and wait for routes within a deadline.
 *
 * @param vm Target VM.
 * @param deadline Timepoint by which in-flight route handlers must quiesce.
 *
 * @retval 0 Physical delivery stopped and routes quiesced before @p deadline.
 * @retval -EINVAL @p vm is NULL.
 * @retval -ETIMEDOUT @p deadline expired while route handlers remained claimed.
 * @retval <0 Negative errno returned by gicv3_virt_stop().
 */
int zvisor_vgic_stop_timeout(const struct zvisor_vm *vm,
			     k_timepoint_t deadline);

/**
 * @brief Stop physical delivery, remove all routes, and quiesce handlers.
 *
 * @param vm Target VM; ignored when NULL.
 */
void zvisor_vgic_release(const struct zvisor_vm *vm);

/** @} */

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_ARCH_ARM64_CORE_ZVISOR_VIRQ_H_ */
