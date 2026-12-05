/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Instantiate the VM objects generated from the Host devicetree.
 */

#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>
#include <zephyr/zvisor/internal/vaddr.h>
#include <zephyr/zvisor/internal/vcpu.h>
#include <zephyr/zvisor/internal/vdev.h>
#include <zephyr/zvisor/internal/vm.h>
#include <zephyr/zvisor_generated.h>

BUILD_ASSERT((uint64_t)CONFIG_SRAM_SIZE <= (UINT64_MAX / 1024ULL),
	     "CONFIG_SRAM_SIZE overflows 64-bit byte size");
BUILD_ASSERT(((uint64_t)CONFIG_ZVISOR_REGION_ALIGNMENT > 0ULL) &&
	     (((uint64_t)CONFIG_ZVISOR_REGION_ALIGNMENT &
	       ((uint64_t)CONFIG_ZVISOR_REGION_ALIGNMENT - 1ULL)) == 0ULL),
	     "CONFIG_ZVISOR_REGION_ALIGNMENT must be a power of two");
BUILD_ASSERT(ZVISOR_GENERATED_MAX_VCPUS_PER_VM <= CONFIG_MP_MAX_NUM_CPUS,
	     "VM vCPUs exceed CONFIG_MP_MAX_NUM_CPUS");
BUILD_ASSERT((ZVISOR_GENERATED_IVSHMEM_FLAT_COUNT == 0) ||
	     IS_ENABLED(CONFIG_ZVISOR_IVSHMEM_FLAT),
	     "qemu,ivshmem-flat requires CONFIG_ZVISOR_IVSHMEM_FLAT");

/*
 * VM, vCPU and storage helpers are private to the generated descriptors:
 * production VMs exist only through the Devicetree-driven instantiations
 * below, not through handwritten C definitions.
 */
#define ZVISOR_VM_DECLARE(vm_name) extern const struct zvisor_vm vm_name

#define ZVISOR_VM_DATA_DEFINE(vm_name) \
	static struct zvisor_vm_data zvisor_vm_data_##vm_name

#define ZVISOR_VM_DEFINE(vm_name, vm_config)                               \
	ZVISOR_VM_DECLARE(vm_name);                                        \
	ZVISOR_VM_DATA_DEFINE(vm_name);                                    \
	const STRUCT_SECTION_ITERABLE(zvisor_vm, vm_name) = {              \
		.config = (vm_config),                                      \
		.data = &zvisor_vm_data_##vm_name,                          \
	}

#define ZVISOR_VCPU_DATA_DEFINE(vcpu_name, vcpu_count) \
	static struct zvisor_vcpu_data vcpu_name[vcpu_count]

#define ZVISOR_DT_VM_PREPARE(vm_sym, payload_tok)                                                  \
	ZVISOR_VM_DECLARE(vm_sym);                                                                 \
	extern const uint8_t payload_tok##_start[];                                                \
	extern const uint8_t payload_tok##_end[];                                                  \
	extern const uint8_t payload_tok##_boot_arg0[];                                            \
	extern const uint8_t payload_tok##_boot_arg1[];                                            \
	extern const uint8_t payload_tok##_boot_arg2[];                                            \
	extern const uint8_t payload_tok##_boot_arg3[];                                            \
	extern const uint8_t payload_tok##_entry_gpa[]

#define ZVISOR_DT_VCPU_CONFIG(id_val, pcpu_val)                                                    \
	{                                                                                          \
		.id = UINT64_C(id_val),                                                            \
		.pcpu = UINT64_C(pcpu_val),                                                        \
	}

#define ZVISOR_DT_VCPU_CONFIGS_DEFINE(vm_sym, ...)                                                 \
	static const struct zvisor_vcpu_config vm_sym##_vcpu_configs[] = {                         \
		__VA_ARGS__                                                                        \
	}

#define ZVISOR_DT_VCPU_ENTRY(vm_sym, idx)                                                          \
	{                                                                                          \
		.vm = &vm_sym,                                                                     \
		.config = &vm_sym##_vcpu_configs[idx],                                             \
		.data = &vm_sym##_vcpu_data[idx],                                                  \
	}

#define ZVISOR_DT_VCPUS_DEFINE(vm_sym, count, ...)                                                 \
	ZVISOR_VCPU_DATA_DEFINE(vm_sym##_vcpu_data, count);                                        \
	static const struct zvisor_vcpu vm_sym##_vcpus[] = {                                       \
		__VA_ARGS__                                                                        \
	}

#define ZVISOR_DT_VDEV_CONFIG(irq_val, prio_val, edge_val, group_val)                              \
	{                                                                                          \
		.irq = (irq_val),                                                                  \
		.irq_priority = (prio_val),                                                        \
		.irq_edge = (edge_val),                                                            \
		.group_id = (group_val),                                                           \
	}

#define ZVISOR_DT_VDEV_CONFIGS_DEFINE(vm_sym, ...)                                                 \
	static const struct zvisor_vdev_config vm_sym##_vdev_configs[] = {                         \
		__VA_ARGS__                                                                        \
	}

#define ZVISOR_DT_VDEV_ENTRY(vm_sym, path_str, compat_str, idx)                                    \
	{                                                                                          \
		.name = (path_str),                                                                \
		.compatible = (compat_str),                                                        \
		.config = &vm_sym##_vdev_configs[idx],                                             \
		.data = &vm_sym##_vdev_data[idx],                                                  \
	}

#define ZVISOR_DT_VDEVS_DEFINE(vm_sym, count, ...)                                                 \
	static struct zvisor_vdev_data vm_sym##_vdev_data[count];                                  \
	static const struct zvisor_vdev vm_sym##_vdevs[] = {                                       \
		__VA_ARGS__                                                                        \
	}

#define ZVISOR_DT_VDEVS_PTR(vm_sym)   vm_sym##_vdevs
#define ZVISOR_DT_VDEVS_COUNT(vm_sym) ARRAY_SIZE(vm_sym##_vdevs)

#define ZVISOR_DT_VDEV_WINDOW(vm_sym, dev_idx, reg_idx_val)                                        \
	{                                                                                          \
		.vdev = &vm_sym##_vdevs[dev_idx],                                                  \
		.reg_index = (reg_idx_val),                                                        \
	}

#define ZVISOR_DT_VDEV_WINDOWS_DEFINE(vm_sym, ...)                                                 \
	static const struct zvisor_vdev_window vm_sym##_vdev_windows[] = {                         \
		__VA_ARGS__                                                                        \
	}

#define ZVISOR_DT_PASSTHROUGH(host_irq_val, guest_irq_val, prio_val)                               \
	{                                                                                          \
		.host_irq = (host_irq_val),                                                        \
		.guest_irq = (guest_irq_val),                                                      \
		.priority = (prio_val),                                                            \
	}

#define ZVISOR_DT_PASSTHROUGHS_DEFINE(vm_sym, ...)                                                 \
	static const struct zvisor_passthrough vm_sym##_passthroughs[] = {                         \
		__VA_ARGS__                                                                        \
	}

#define ZVISOR_DT_PASSTHROUGHS_PTR(vm_sym)   vm_sym##_passthroughs
#define ZVISOR_DT_PASSTHROUGHS_COUNT(vm_sym) ARRAY_SIZE(vm_sym##_passthroughs)

#define ZVISOR_DT_ADDR_RANGE(base_val, size_val, perm_val)                                         \
	{                                                                                          \
		.base = UINT64_C(base_val),                                                        \
		.size = UINT64_C(size_val),                                                        \
		.perm = (perm_val),                                                                \
	}

#define ZVISOR_DT_REGION_RAM(path_str, gpa, hpa, size, perm, is_shared)                            \
	{                                                                                          \
		.name = (path_str),                                                                \
		.type = ZVISOR_REGION_RAM,                                                         \
		.guest = ZVISOR_DT_ADDR_RANGE(gpa, size, perm),                                    \
		.host = ZVISOR_DT_ADDR_RANGE(hpa, size, perm),                                     \
		.shareable = (is_shared),                                                          \
	}

#define ZVISOR_DT_REGION_MMIO_EMULATED(vm_sym, path_str, gpa, size, perm, win_idx)                 \
	{                                                                                          \
		.name = (path_str),                                                                \
		.type = ZVISOR_REGION_MMIO_EMULATED,                                               \
		.guest = ZVISOR_DT_ADDR_RANGE(gpa, size, perm),                                    \
		.vdev_window = &vm_sym##_vdev_windows[win_idx],                                    \
	}

#define ZVISOR_DT_REGION_MMIO_PASSTHROUGH(path_str, gpa, hpa, size, perm)                          \
	{                                                                                          \
		.name = (path_str),                                                                \
		.type = ZVISOR_REGION_MMIO_PASSTHROUGH,                                            \
		.guest = ZVISOR_DT_ADDR_RANGE(gpa, size, perm),                                    \
		.host = ZVISOR_DT_ADDR_RANGE(hpa, size, perm),                                     \
	}

#define ZVISOR_DT_VADDR_DEFINE(vm_sym, ...)                                                        \
	static const struct zvisor_vaddr_region vm_sym##_regions[] = {                             \
		__VA_ARGS__                                                                        \
	};                                                                                         \
	static const struct zvisor_vaddr_config vm_sym##_vaddr_config = {                          \
		.regions = vm_sym##_regions,                                                       \
		.region_count = ARRAY_SIZE(vm_sym##_regions),                                      \
	};                                                                                         \
	static const struct zvisor_vaddr vm_sym##_vaddr = {                                        \
		.config = &vm_sym##_vaddr_config,                                                  \
	}

#define ZVISOR_DT_VM_DEFINE(vm_sym, id_val, boot_idx, vdevs_ptr, vdev_cnt, pt_ptr, pt_cnt,         \
			    payload_tok, load_gpa_val)                                             \
	static const struct zvisor_vm_config vm_sym##_config = {                                   \
		.id = (id_val),                                                                    \
		.vcpus = vm_sym##_vcpus,                                                           \
		.vcpu_count = ARRAY_SIZE(vm_sym##_vcpus),                                          \
		.boot = {                                                                          \
			.vcpu = &vm_sym##_vcpus[boot_idx],                                         \
			.params = {                                                                \
				.entry_gpa = (uint64_t)(uintptr_t)payload_tok##_entry_gpa,         \
				.args = {                                                          \
					(uint64_t)(uintptr_t)payload_tok##_boot_arg0,              \
					(uint64_t)(uintptr_t)payload_tok##_boot_arg1,              \
					(uint64_t)(uintptr_t)payload_tok##_boot_arg2,              \
					(uint64_t)(uintptr_t)payload_tok##_boot_arg3,              \
				},                                                                 \
			},                                                                         \
		},                                                                                 \
		.vdevs = (vdevs_ptr),                                                              \
		.vdev_count = (vdev_cnt),                                                          \
		.passthroughs = (pt_ptr),                                                          \
		.passthrough_count = (pt_cnt),                                                     \
		.vaddr = &vm_sym##_vaddr,                                                          \
		.payload = {                                                                       \
			.start = payload_tok##_start,                                              \
			.end = payload_tok##_end,                                                  \
			.load_gpa = UINT64_C(load_gpa_val),                                        \
		},                                                                                 \
	};                                                                                         \
	ZVISOR_VM_DEFINE(vm_sym, &vm_sym##_config);                                                \
	BUILD_ASSERT((UINT64_C(load_gpa_val) % CONFIG_ZVISOR_REGION_ALIGNMENT) == 0U,              \
		     "payload load GPA is not aligned to CONFIG_ZVISOR_REGION_ALIGNMENT")

#include "zvisor_vms.inc"
