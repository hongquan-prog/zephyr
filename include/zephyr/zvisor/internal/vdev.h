/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief ZVisor virtual device and MMIO access contracts.
 */

#ifndef ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VDEV_H_
#define ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VDEV_H_

#include <stdbool.h>

#include <zephyr/sys/atomic.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/types.h>
#include <zephyr/zvisor/internal/vaddr.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

struct zvisor_vm;
struct zvisor_vcpu;
struct zvisor_vdev;

/**
 * @name Virtual Device Backend Registration
 * @{
 */

/** Bind an MMIO region to one register window of an emulated device. */
struct zvisor_vdev_window {
	/** Device providing the register window. */
	const struct zvisor_vdev *vdev;
	/** Zero-based window index in the device's register list. */
	uint32_t reg_index;
};

/** Operations of one emulated device model. */
struct zvisor_vdev_api {
	/** Devicetree compatible string. */
	const char *compatible;

	/**
	 * @brief Create one device instance.
	 *
	 * @param vm VM that owns the device.
	 * @param vdev Device descriptor.
	 * @param[out] instance Destination for the backend instance; set to
	 *             NULL on failure.
	 *
	 * @retval 0 The instance was created.
	 * @retval -EINVAL Invalid argument or device descriptor.
	 * @retval -ENOSPC The model has no free instance slot.
	 * @retval -ENOTSUP The requested instance is not supported.
	 */
	int (*create)(const struct zvisor_vm *vm, const struct zvisor_vdev *vdev,
		      void **instance);

	/**
	 * @brief Reset one device instance to its initial state.
	 *
	 * @param instance Backend instance.
	 */
	void (*reset)(void *instance);

	/**
	 * @brief Destroy one device instance.
	 *
	 * @param instance Backend instance.
	 */
	void (*destroy)(void *instance);

	/**
	 * @brief Return whether the device has a pending interrupt.
	 *
	 * For level-triggered devices (@c irq_edge is false), returns the
	 * current asserted level. For edge-triggered devices (@c irq_edge is
	 * true), returning true consumes one latched event, which the
	 * architecture backend latches as a pending virtual SPI.
	 *
	 * Devices whose interrupt state changes asynchronously outside a Guest
	 * MMIO handler must notify the VM via zvisor_vm_wake() so the
	 * architecture backend resamples pending interrupts before the next
	 * Guest entry.
	 *
	 * @param instance Backend instance.
	 *
	 * @retval true The device has a pending interrupt.
	 * @retval false The device has no pending interrupt.
	 */
	bool (*irq_pending)(void *instance);

	/**
	 * @brief Handle one Guest MMIO read.
	 *
	 * @param instance Backend instance.
	 * @param vcpu vCPU that generated the access.
	 * @param reg_index Zero-based register window index.
	 * @param offset Offset inside the register window.
	 * @param width Access width in bytes.
	 * @param[out] value Destination for the read value.
	 *
	 * @retval 0 The access was handled.
	 * @retval -EACCES The register or access is not permitted.
	 * @retval -ECANCELED A stop request canceled the access.
	 * @retval -ENOTSUP The register window is not handled.
	 */
	int (*read)(void *instance, const struct zvisor_vcpu *vcpu,
		    uint32_t reg_index, uint64_t offset, size_t width,
		    uint64_t *value);

	/**
	 * @brief Handle one Guest MMIO write.
	 *
	 * @param instance Backend instance.
	 * @param vcpu vCPU that generated the access.
	 * @param reg_index Zero-based register window index.
	 * @param offset Offset inside the register window.
	 * @param width Access width in bytes.
	 * @param value Value written by the Guest.
	 *
	 * @retval 0 The access was handled.
	 * @retval -EACCES The register or access is not permitted.
	 * @retval -ECANCELED A stop request canceled the access.
	 * @retval -ENOTSUP The register window is not handled.
	 */
	int (*write)(void *instance, const struct zvisor_vcpu *vcpu,
		     uint32_t reg_index, uint64_t offset, size_t width,
		     uint64_t value);
};

/** One backend implementation registered for a Guest compatible. */
struct zvisor_vdev_backend {
	/** Native Guest compatible string. */
	const char *compatible;
	/** Backend operations. */
	const struct zvisor_vdev_api *api;
};

/**
 * @brief Define one backend in the static vdev registry.
 *
 * @param name Backend record name.
 * @param compat Native Guest compatible string.
 * @param backend_api Backend operations.
 */
#define ZVISOR_VDEV_BACKEND_DEFINE(name, compat, backend_api)              \
	const STRUCT_SECTION_ITERABLE(zvisor_vdev_backend, name) = {       \
		.compatible = (compat),                                    \
		.api = (backend_api),                                      \
	}

/**
 * @brief Validate the complete vdev backend registry.
 *
 * @retval 0 The registry contains no duplicate or malformed records.
 * @retval -EINVAL A duplicate, NULL or empty compatible, or NULL API exists;
 *         a backend implements neither read nor write; or a backend
 *         compatible differs from its API compatible.
 */
int zvisor_vdev_registry_validate(void);

/** @} */

/**
 * @name Virtual Device Descriptors and Resolution
 * @{
 */

/** Immutable virtual device configuration. */
struct zvisor_vdev_config {
	/** Guest interrupt, or 0 when the device has no interrupt. */
	uint32_t irq;
	/** Guest-visible interrupt priority. */
	uint8_t irq_priority;
	/** True when each irq_pending event latches one pending @c irq. */
	bool irq_edge;
	/** Cross-VM peer group identifier for shared virtual devices. */
	uint32_t group_id;
};

/** Mutable virtual device state. */
struct zvisor_vdev_data {
	/**
	 * Backend resolved from the compatible string.
	 *
	 * The device resolver stores it and MMIO dispatch loads it with
	 * atomic pointer operations, so the field must only be accessed
	 * through zvisor_vdev_api() during concurrent operation.
	 */
	const struct zvisor_vdev_api *api;
	/** Device instance returned by zvisor_vdev_api::create. */
	void *instance;
};

/** Read-only virtual device object. */
struct zvisor_vdev {
	/** Devicetree path of the device. */
	const char *name;
	/** Native Guest compatible string. */
	const char *compatible;
	/** Immutable device configuration. */
	const struct zvisor_vdev_config *config;
	/** Mutable device state. */
	struct zvisor_vdev_data *data;
};

/**
 * @brief Return the backend resolved for a device.
 *
 * The pointer is loaded atomically so it can be observed safely by MMIO
 * dispatch while another context resolves the device.
 *
 * @param vdev Device to query.
 *
 * @return Resolved backend, or NULL when @p vdev or its data is NULL or
 *         resolution has not completed.
 */
static inline const struct zvisor_vdev_api *
zvisor_vdev_api(const struct zvisor_vdev *vdev)
{
	if (vdev == NULL || vdev->data == NULL) {
		return NULL;
	}
	return (const struct zvisor_vdev_api *)(uintptr_t)atomic_ptr_get(
		(const atomic_ptr_t *)(uintptr_t)&vdev->data->api);
}

/**
 * @brief Resolve every virtual device backend owned by a VM.
 *
 * Caller must validate the static backend registry once with
 * zvisor_vdev_registry_validate() before resolving VM devices.
 *
 * @param vm VM whose devices are resolved.
 *
 * @retval 0 Every device resolved or already bound to the same API.
 * @retval -EINVAL Invalid VM, device array, descriptor, or conflicting
 *         resolved API; or a device with irq != 0 whose backend has no
 *         irq_pending handler.
 * @retval -ENODEV No backend matches a device compatible.
 */
int zvisor_vdev_resolve_all(const struct zvisor_vm *vm);

/** @} */

/**
 * @name Trapped MMIO Dispatch
 * @{
 */

/** One trapped Guest MMIO access. */
struct zvisor_mmio_access {
	/** vCPU that generated the access. */
	const struct zvisor_vcpu *vcpu;
	/** Guest physical address. */
	uint64_t gpa;
	/** Access width in bytes. */
	size_t width;
	/** True for a write, false for a read. */
	bool write;
	/** Value read or written. */
	uint64_t value;
};

/**
 * @brief Dispatch one MMIO access to the owning virtual device.
 *
 * @param vm VM that owns the address space.
 * @param[in,out] access Trap description and value storage.
 *
 * @retval 0 The access was handled.
 * @retval -EINVAL Invalid arguments or malformed device.
 * @retval -ECANCELED The VM is not RUNNING.
 * @retval -ENOENT No region contains the GPA.
 * @retval -EACCES The access is not an allowed emulated MMIO access.
 * @retval -ENOSYS The device does not implement the requested direction.
 */
int zvisor_mmio_dispatch(const struct zvisor_vm *vm,
			 struct zvisor_mmio_access *access);

/** @} */

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ZVISOR_INTERNAL_VDEV_H_ */
