/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Internal ZVisor shell helper interfaces.
 */

#ifndef ZEPHYR_SUBSYS_ZVISOR_SHELL_SHELL_H_
#define ZEPHYR_SUBSYS_ZVISOR_SHELL_SHELL_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/shell/shell.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @cond INTERNAL_HIDDEN */

struct zvisor_vm;
struct zvisor_vcpu;

/**
 * @name Shell Formatting and Context
 * @{
 */

/** Buffer size in bytes for a formatted VM shell label (``vm<id>``). */
#define ZVISOR_SHELL_VM_LABEL_SIZE 16U

/** Context passed to zvisor_vm_foreach() callbacks that print to a shell. */
struct zvisor_shell_user_data {
	/** Target shell instance for command output. */
	const struct shell *sh;
	/** Optional command-specific callback context. */
	void *user_data;
};

/**
 * @brief Format a VM's canonical shell label (``vm<id>``).
 *
 * @param vm Target VM.
 * @param[out] label Destination buffer for the NUL-terminated label string.
 * @param size Size of @p label in bytes; no output is written when zero.
 */
void zvisor_shell_vm_label_get(
	const struct zvisor_vm *vm, char *label, size_t size);

/** @} */

/**
 * @name Shell Target Resolution and Completion
 * @{
 */

/**
 * @brief Resolve a shell ``<vm>`` selector to a published VM handle.
 *
 * Prints an error message to @p sh when ZVisor is uninitialized or no VM
 * matches @p selector.
 *
 * @param sh Shell instance for error reporting.
 * @param selector Canonical VM label string (for example ``vm0``).
 * @param[out] vm Destination for the matched VM handle on success.
 *
 * @retval 0 Matching VM found and stored in @p vm.
 * @retval -EINVAL @p sh, @p selector, or @p vm is NULL.
 * @retval -EINPROGRESS ZVisor system initialization has not completed yet.
 * @retval -ENOENT No published VM matches @p selector.
 * @retval <0 Negative errno returned by zvisor_vm_foreach().
 */
int zvisor_shell_find_vm(const struct shell *sh, const char *selector,
			 const struct zvisor_vm **vm);

/**
 * @brief Resolve a shell ``<vcpu>`` selector to a vCPU within a VM.
 *
 * Parses @p selector as a decimal vCPU identifier and reports invalid values
 * to @p sh.
 *
 * @param sh Shell instance for error reporting.
 * @param vm Owning VM to search.
 * @param selector Decimal vCPU identifier string.
 * @param[out] vcpu Destination for the matched vCPU handle on success.
 *
 * @retval 0 Matching vCPU found and stored in @p vcpu.
 * @retval -EINVAL @p selector is not a valid vCPU identifier for @p vm.
 */
int zvisor_shell_find_vcpu(const struct shell *sh, const struct zvisor_vm *vm,
			   const char *selector, const struct zvisor_vcpu **vcpu);

/**
 * @brief Provide dynamic shell completion entries for ``<vm>`` arguments.
 *
 * Intended for use with ``SHELL_DYNAMIC_CMD_CREATE()``. Returns VMs ordered by
 * ascending numeric identifier and leaves @p entry->syntax NULL once @p idx
 * reaches the end of the VM set.
 *
 * @param idx Zero-based completion index.
 * @param[out] entry Completion entry populated by the shell subsystem.
 */
void zvisor_shell_vm_dynamic_get(size_t idx, struct shell_static_entry *entry);

/** @} */

/** @endcond */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SUBSYS_ZVISOR_SHELL_SHELL_H_ */
