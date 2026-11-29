/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZVISOR_TEST_VM_RUNTIME_H_
#define ZVISOR_TEST_VM_RUNTIME_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/zvisor/internal/vm.h>

#include "guest_layout.h"
#include "vcpu_thread.h"
#include "zvisor/arm64.h"

#define MGMT_CPU         0U
#define VCPU_CPU         1U
#define TIMEOUT          K_SECONDS(2)
#define WAIT_US          2000000U
#define CONTROL_PRIORITY K_PRIO_PREEMPT(1)

extern const struct zvisor_vm *test_vm;
extern const struct zvisor_vcpu *test_vcpu;
extern struct zvisor_vcpu_thread *test_target;

void *vm_runtime_setup(void);
void vm_runtime_before(void *unused);
void vm_runtime_after(void *unused);

uint32_t guest_status(size_t offset);
void send_command(uint8_t command);
bool guest_waiting(void);
bool guest_entered(void);
void vm_start_guest(void);
void wait_for_guest(uint32_t previous_waits);
void wait_for_boot(void);
void check_psci(uint8_t command, int32_t expected);
void check_quiescence(enum zvisor_vm_state state);
void helper_run(unsigned int cpu, k_thread_entry_t entry, void *arg);
void enter_spin(void);

#endif /* ZVISOR_TEST_VM_RUNTIME_H_ */
