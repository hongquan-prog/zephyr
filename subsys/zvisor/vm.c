/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <inttypes.h>

#include <zephyr/logging/log.h>

#include "zvisor_priv.h"

LOG_MODULE_REGISTER(zvisor_vm, CONFIG_ZVISOR_VM_LOG_LEVEL);

#define VM_LIVE_STATES                                                    \
	((uint32_t)ZVISOR_VM_STATE_BIT(ZVISOR_VM_READY) |                 \
	 (uint32_t)ZVISOR_VM_STATE_BIT(ZVISOR_VM_RUNNING) |               \
	 (uint32_t)ZVISOR_VM_STATE_BIT(ZVISOR_VM_STOPPED) |               \
	 (uint32_t)ZVISOR_VM_STATE_BIT(ZVISOR_VM_FAULTED))

/* The requesting vCPU already closed admission and requested every vCPU to stop. */
static void power_expire_locked(struct zvisor_vm_data *data)
{
	/* A late callback must never cancel a new request with a later deadline. */
	if (data->state == ZVISOR_VM_RUNNING && data->power_action != ZVISOR_VM_POWER_NONE &&
	    sys_timepoint_expired(data->power_deadline)) {
		data->power_action = ZVISOR_VM_POWER_NONE;
		data->fault_pending = true;
		(void)k_event_post(&data->fault_event, BIT(0));
	}
}

static void power_timeout(struct k_timer *timer)
{
	struct zvisor_vm_data *data = CONTAINER_OF(timer, struct zvisor_vm_data, power_timer);
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	power_expire_locked(data);
	k_spin_unlock(&data->lock, key);
}

void zvisor_vm_state_set(const struct zvisor_vm *vm, enum zvisor_vm_state state)
{
	struct zvisor_vm_data *data = vm->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	enum zvisor_vm_state previous = data->state;

	data->state = state;
	data->stop_requested = false;
	data->power_action = ZVISOR_VM_POWER_NONE;
	if (state == ZVISOR_VM_READY || state == ZVISOR_VM_DEFINED) {
		data->fault_pending = false;
		(void)k_event_clear(&data->fault_event, BIT(0));
	} else if (state == ZVISOR_VM_FAULTED) {
		data->fault_pending = true;
		(void)k_event_post(&data->fault_event, BIT(0));
	} else {
		/* Keep fault_pending unchanged for other states. */
	}
	k_spin_unlock(&data->lock, key);
	LOG_DBG("vm%" PRIu32 ": state %s -> %s", vm->config->id,
		zvisor_vm_state_str(previous), zvisor_vm_state_str(state));
}

struct zvisor_vm_arch *zvisor_vm_arch_data_get(const struct zvisor_vm *vm)
{
	__ASSERT_NO_MSG(vm != NULL && vm->data != NULL);
	return vm->data->arch;
}

void zvisor_vm_arch_data_set(const struct zvisor_vm *vm,
			     struct zvisor_vm_arch *arch)
{
	__ASSERT_NO_MSG(vm != NULL && vm->data != NULL && arch != NULL);
	__ASSERT_NO_MSG(vm->data->arch == NULL || vm->data->arch == arch);
	vm->data->arch = arch;
}

enum zvisor_vm_state zvisor_vm_state_get(const struct zvisor_vm *vm)
{
	k_spinlock_key_t key;
	enum zvisor_vm_state state;

	__ASSERT_NO_MSG(vm != NULL && vm->data != NULL);
	key = k_spin_lock(&vm->data->lock);
	state = vm->data->state;
	k_spin_unlock(&vm->data->lock, key);
	__ASSERT_NO_MSG(state != ZVISOR_VM_STATE_UNSET);
	return state;
}

bool zvisor_vm_is_published(const struct zvisor_vm *vm)
{
	if (vm == NULL || vm->data == NULL) {
		return false;
	}
	return atomic_get(&vm->data->managed) != 0 && zvisor_vms_accessible();
}

int zvisor_vm_status_get(const struct zvisor_vm *vm,
			 struct zvisor_vm_status *status)
{
	k_spinlock_key_t key;

	if (vm == NULL || vm->config == NULL || vm->data == NULL ||
	    status == NULL) {
		return -EINVAL;
	}
	if (!zvisor_vm_is_published(vm)) {
		return -ENODEV;
	}
	key = k_spin_lock(&vm->data->lock);
	status->id = vm->config->id;
	status->vcpu_count = vm->config->vcpu_count;
	status->state = vm->data->state;
	status->fault_pending = vm->data->fault_pending;
	k_spin_unlock(&vm->data->lock, key);
	return 0;
}

int zvisor_vm_fault_wait(const struct zvisor_vm *vm, k_timeout_t timeout)
{
	k_spinlock_key_t key;
	bool faulted;
	uint32_t events;

	if (vm == NULL || vm->data == NULL) {
		return -EINVAL;
	}
	if (k_is_in_isr() && !K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		return -EINVAL;
	}
	if (!zvisor_vm_is_published(vm)) {
		return -ENODEV;
	}
	key = k_spin_lock(&vm->data->lock);
	faulted = vm->data->fault_pending ||
		  vm->data->state == ZVISOR_VM_FAULTED;
	if (!faulted) {
		(void)k_event_clear(&vm->data->fault_event, BIT(0));
	}
	k_spin_unlock(&vm->data->lock, key);
	if (faulted) {
		return 0;
	}
	if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		return -EAGAIN;
	}
	events = k_event_wait(&vm->data->fault_event, BIT(0), false, timeout);
	return (events & BIT(0)) != 0U ? 0 : -ETIMEDOUT;
}

bool zvisor_vm_fault_pending(const struct zvisor_vm *vm)
{
	k_spinlock_key_t key;
	bool pending;

	if (vm == NULL || vm->data == NULL) {
		return false;
	}
	key = k_spin_lock(&vm->data->lock);
	pending = vm->data->fault_pending;
	k_spin_unlock(&vm->data->lock, key);
	return pending;
}

bool zvisor_vm_operation_begin(const struct zvisor_vm *vm)
{
	struct zvisor_vm_data *data;
	k_spinlock_key_t key;
	bool admitted = false;

	if (vm == NULL || vm->data == NULL) {
		return false;
	}
	data = vm->data;
	key = k_spin_lock(&data->lock);
	if (data->state == ZVISOR_VM_RUNNING && !data->stop_requested &&
	    !data->fault_pending && data->active_ops < UINT32_MAX) {
		data->active_ops++;
		admitted = true;
	}
	k_spin_unlock(&data->lock, key);
	return admitted;
}

void zvisor_vm_operation_end(const struct zvisor_vm *vm)
{
	struct zvisor_vm_data *data;
	k_spinlock_key_t key;
	bool notify = false;

	if (vm == NULL || vm->data == NULL) {
		return;
	}
	data = vm->data;
	key = k_spin_lock(&data->lock);
	if (data->active_ops != 0U) {
		data->active_ops--;
		notify = data->stop_requested && data->active_ops == 0U;
	}
	k_spin_unlock(&data->lock, key);
	if (notify) {
		k_sem_give(&data->ops_drained);
	}
}

uint32_t zvisor_vm_active_ops(const struct zvisor_vm *vm)
{
	struct zvisor_vm_data *data;
	k_spinlock_key_t key;
	uint32_t active;

	if (vm == NULL || vm->data == NULL) {
		return 0U;
	}
	data = vm->data;
	key = k_spin_lock(&data->lock);
	active = data->active_ops;
	k_spin_unlock(&data->lock, key);
	return active;
}

/*
 * Resolve the physical CPU assigned to every vCPU to a Zephyr logical CPU and
 * store the immutable mapping in the VM runtime. An unavailable CPU leaves the
 * entry invalid so CPU validation rejects the assignment before publication.
 */
static int vm_resolve_cpus(const struct zvisor_vm *vm)
{
	const struct zvisor_vm_config *config = vm->config;
	struct zvisor_vm_data *data = vm->data;
	size_t count = config->vcpu_count;

	if (count == 0U || count > ARRAY_SIZE(data->cpus)) {
		LOG_ERR("vm%" PRIu32 ": invalid vCPU count %zu", config->id, count);
		return -EINVAL;
	}
	data->cpu_count = count;
	for (size_t i = 0U; i < count; i++) {
		const struct zvisor_vcpu *vcpu = &config->vcpus[i];
		struct zvisor_vm_cpu *entry = &data->cpus[i];
		unsigned int cpu;
		int ret;

		entry->pcpu = vcpu->config->pcpu;
		entry->lcpu = ZVISOR_LCPU_NONE;
		vcpu->data->lcpu = ZVISOR_LCPU_NONE;
		ret = zvisor_arch_cpu_phys_to_logical(entry->pcpu, &cpu);
		if (ret != 0) {
			LOG_DBG("vm%" PRIu32 ": physical CPU %" PRIu64
				" is unavailable (%d)",
				config->id, entry->pcpu, ret);
			continue;
		}
		if (cpu >= arch_num_cpus()) {
			LOG_DBG("vm%" PRIu32 ": physical CPU %" PRIu64
				" resolves to unavailable logical CPU %u",
				config->id, entry->pcpu, cpu);
			continue;
		}
		for (size_t j = 0U; j < i; j++) {
			if (data->cpus[j].lcpu == cpu) {
				LOG_ERR("vm%" PRIu32 ": physical CPUs %" PRIu64
					" and %" PRIu64 " share logical CPU %u",
					config->id, data->cpus[j].pcpu,
					entry->pcpu, cpu);
				return -EINVAL;
			}
		}
		entry->lcpu = cpu;
		vcpu->data->lcpu = cpu;
	}
	return 0;
}

static int vm_cpu_mapping_ready(const struct zvisor_vm *vm)
{
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		const struct zvisor_vcpu *vcpu = &vm->config->vcpus[i];

		if (vcpu->data->lcpu == ZVISOR_LCPU_NONE) {
			LOG_ERR("vm%" PRIu32 ": vCPU %" PRIu64 " physical CPU %" PRIu64
				" is unavailable",
				vm->config->id, vcpu->config->id, vcpu->config->pcpu);
			return -ENOENT;
		}
	}
	return vm->config->vcpu_count == 0U ? -ENOENT : 0;
}

static int vm_validate_resources(const struct zvisor_vm *vm)
{
	const struct zvisor_vm_config *config = vm->config;
	const struct zvisor_vaddr_config *vaddr;

	if (config == NULL || config->vaddr == NULL || config->vaddr->config == NULL) {
		return -EINVAL;
	}
	vaddr = config->vaddr->config;
	for (size_t i = 0U; i < vaddr->region_count; i++) {
		const struct zvisor_vaddr_region *region = &vaddr->regions[i];

		if (region->type != ZVISOR_REGION_RAM &&
		    region->type != ZVISOR_REGION_MMIO_PASSTHROUGH) {
			continue;
		}
		if (region->guest.size == 0ULL || region->host.size == 0ULL) {
			LOG_ERR("vm%" PRIu32 ": region %s has empty range",
				config->id, region->name != NULL ? region->name : "");
			return -EINVAL;
		}
		if (((region->guest.base | region->host.base |
		      region->guest.size | region->host.size) %
		     (uint64_t)CONFIG_ZVISOR_REGION_ALIGNMENT) != 0ULL) {
			LOG_ERR("vm%" PRIu32 ": region %s violates CONFIG_ZVISOR_REGION_ALIGNMENT",
				config->id, region->name != NULL ? region->name : "");
			return -EINVAL;
		}
		if (CONFIG_SRAM_SIZE > 0) {
			bool disjoint;
			int ret = zvisor_range_disjoint(
				region->host.base, region->host.size,
				(uint64_t)CONFIG_SRAM_BASE_ADDRESS,
				(uint64_t)CONFIG_SRAM_SIZE * 1024ULL, &disjoint);

			if (ret != 0) {
				return ret;
			}
			if (!disjoint) {
				LOG_ERR("vm%" PRIu32 ": region %s overlaps Host SRAM",
					config->id, region->name != NULL ? region->name : "");
				return -EINVAL;
			}
		}
	}
	for (size_t i = 0U; i < config->passthrough_count; i++) {
		if (config->passthroughs[i].host_irq >= (uint32_t)CONFIG_NUM_IRQS) {
			LOG_ERR("vm%" PRIu32 ": passthrough Host IRQ %" PRIu32
				" exceeds CONFIG_NUM_IRQS",
				config->id, config->passthroughs[i].host_irq);
			return -EINVAL;
		}
	}
	return 0;
}

int zvisor_vm_prepare(const struct zvisor_vm *vm)
{
	struct zvisor_vm_data *data;
	k_spinlock_key_t key;
	int ret;

	if (vm == NULL) {
		return -EINVAL;
	}
	if (zvisor_vm_is_published(vm) &&
	    zvisor_vm_state_get(vm) != ZVISOR_VM_DEFINED) {
		return -EBUSY;
	}

	ret = vm_validate_resources(vm);
	if (ret != 0) {
		return ret;
	}

	/*
	 * Resolve backends before publishing any device API; an unknown
	 * backend returns -ENODEV without mutating any vdev->data->api.
	 */
	ret = zvisor_vdev_resolve_all(vm);
	if (ret != 0) {
		return ret;
	}
	ret = zvisor_payload_validate(vm);
	if (ret != 0) {
		return ret;
	}
	ret = k_mutex_init(&vm->data->control_mutex);
	if (ret != 0) {
		return ret;
	}
	k_event_init(&vm->data->fault_event);
	k_timer_init(&vm->data->power_timer, power_timeout, NULL);
	k_sem_init(&vm->data->ops_drained, 0, 1);
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		zvisor_vcpu_init(&vm->config->vcpus[i]);
	}
	ret = vm_resolve_cpus(vm);
	if (ret != 0) {
		return ret;
	}
	data = vm->data;
	key = k_spin_lock(&data->lock);
	data->state = ZVISOR_VM_DEFINED;
	data->power_action = ZVISOR_VM_POWER_NONE;
	data->stop_requested = false;
	data->fault_pending = false;
	k_spin_unlock(&data->lock, key);
	LOG_DBG("vm%" PRIu32 ": prepared vcpus=%zu boot-vcpu=%" PRIu64,
		vm->config->id, vm->config->vcpu_count,
		vm->config->boot.vcpu->config->id);
	return 0;
}

static void vcpus_reset(const struct zvisor_vm *vm)
{
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		zvisor_vcpu_reset(&vm->config->vcpus[i]);
	}
}

static void regions_log(const struct zvisor_vm *vm)
{
	const struct zvisor_vaddr_config *space = vm->config->vaddr->config;

	for (size_t i = 0U; i < space->region_count; i++) {
		const struct zvisor_vaddr_region *region = &space->regions[i];
		uint64_t hpa;
		int ret;

		if (region->vdev_window != NULL) {
			LOG_DBG("vm%" PRIu32 ": region %s gpa=%#" PRIx64 " size=%#" PRIx64
				" perm=%#" PRIx32 " emulated", vm->config->id, region->name,
				region->guest.base, region->guest.size, region->guest.perm);
			continue;
		}
		ret = zvisor_vaddr_region_hpa_get(region, &hpa);
		if (ret != 0) {
			LOG_ERR("vm%" PRIu32 ": region %s physical address failed (%d)",
				vm->config->id, region->name, ret);
			continue;
		}
		LOG_DBG("vm%" PRIu32 ": region %s gpa=%#" PRIx64 " hpa=%#" PRIx64
			" size=%#" PRIx64 " perm=%#" PRIx32 " direct", vm->config->id,
			region->name, region->guest.base, hpa, region->guest.size,
			region->guest.perm);
	}
}

static void vm_control_unlock(const struct zvisor_vm *vm, k_timepoint_t deadline);

static int vm_control(const struct zvisor_vm *vm,
		      int (*operation)(const struct zvisor_vm *target), const char *name)
{
	int ret;

	if (vm == NULL) {
		return -EINVAL;
	}
	if (!zvisor_vm_is_published(vm)) {
		return -ENODEV;
	}
	LOG_DBG("vm%" PRIu32 ": %s requested", vm->config->id, name);
	ret = k_mutex_lock(&vm->data->control_mutex, K_FOREVER);
	if (ret != 0) {
		return ret;
	}
	LOG_DBG("vm%" PRIu32 ": %s begin", vm->config->id, name);
	ret = operation(vm);
	LOG_DBG("vm%" PRIu32 ": %s end ret=%d", vm->config->id, name, ret);
	/* Fault completion after the transaction keeps its own bounded budget. */
	vm_control_unlock(
		vm, sys_timepoint_calc(K_MSEC(CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS)));
	return ret;
}

static int vm_create_locked(const struct zvisor_vm *vm)
{
	const char *phase = "virtual device creation";
	int ret;

	if (zvisor_vm_state_get(vm) != ZVISOR_VM_DEFINED) {
		return -EALREADY;
	}
	ret = vm_cpu_mapping_ready(vm);
	if (ret != 0) {
		return ret;
	}
	regions_log(vm);
	ret = zvisor_vdev_create_all(vm);
	if (ret == 0) {
		LOG_DBG("vm%" PRIu32 ": virtual devices ready", vm->config->id);
		phase = "address mapping";
		ret = zvisor_arch_vm_map(vm, vm->config->vaddr->config->regions,
					 vm->config->vaddr->config->region_count);
		if (ret != 0) {
			LOG_ERR("vm%" PRIu32 ": address mapping failed (%d)",
				vm->config->id, ret);
			zvisor_vdev_destroy_all(vm);
			zvisor_vm_state_set(vm, ZVISOR_VM_DEFINED);
			return ret;
		}
		phase = "architecture setup";
		ret = zvisor_arch_vm_create(vm);
		if (ret == 0) {
			LOG_DBG("vm%" PRIu32 ": architecture ready backend=%s",
				vm->config->id, zvisor_arch_name_get());
			phase = "private RAM initialization";
			ret = zvisor_private_ram_clear(vm);
		}
		if (ret == 0) {
			phase = "payload loading";
			ret = zvisor_payload_load(vm, zvisor_arch_payload_copy);
		}
		if (ret != 0) {
			int destroy_ret = zvisor_arch_vm_destroy(vm);

			if (destroy_ret != 0) {
				LOG_ERR("vm%" PRIu32 ": rollback destroy failed (%d)",
					vm->config->id, destroy_ret);
				zvisor_vm_state_set(vm, ZVISOR_VM_FAULTED);
				return destroy_ret;
			}
			zvisor_vdev_destroy_all(vm);
			zvisor_vm_state_set(vm, ZVISOR_VM_DEFINED);
			return ret;
		}
	}
	if (ret != 0) {
		LOG_ERR("vm%" PRIu32 ": %s failed (%d)", vm->config->id, phase, ret);
		zvisor_vdev_destroy_all(vm);
		zvisor_vm_state_set(vm, ZVISOR_VM_DEFINED);
		return ret;
	}
	vcpus_reset(vm);
	ret = zvisor_vcpu_threads_create(vm);
	if (ret != 0) {
		int destroy_ret;

		LOG_ERR("vm%" PRIu32 ": vCPU thread creation failed (%d)",
			vm->config->id, ret);
		destroy_ret = zvisor_arch_vm_destroy(vm);
		if (destroy_ret != 0) {
			LOG_ERR("vm%" PRIu32 ": rollback destroy failed (%d)",
				vm->config->id, destroy_ret);
			zvisor_vm_state_set(vm, ZVISOR_VM_FAULTED);
			return destroy_ret;
		}
		zvisor_vdev_destroy_all(vm);
		zvisor_vm_state_set(vm, ZVISOR_VM_DEFINED);
		return ret;
	}
	zvisor_vm_state_set(vm, ZVISOR_VM_READY);
	zvisor_arch_vm_dev_irq_notify(vm);
	return 0;
}

int zvisor_vm_create(const struct zvisor_vm *vm)
{
	return vm_control(vm, vm_create_locked, "create");
}

static int vm_stop_locked(const struct zvisor_vm *vm);

static int vm_destroy_locked(const struct zvisor_vm *vm)
{
	enum zvisor_vm_state state = zvisor_vm_state_get(vm);
	int ret;

	if (state == ZVISOR_VM_DEFINED) {
		return 0;
	}
	if ((VM_LIVE_STATES & (uint32_t)ZVISOR_VM_STATE_BIT(state)) == 0U) {
		return -EALREADY;
	}
	ret = vm_stop_locked(vm);
	if (ret != 0) {
		return ret;
	}
	ret = zvisor_vcpu_threads_destroy(vm);
	if (ret != 0) {
		return ret;
	}
	ret = zvisor_arch_vm_destroy(vm);
	if (ret != 0) {
		zvisor_vm_state_set(vm, ZVISOR_VM_FAULTED);
		return ret;
	}
	zvisor_vdev_destroy_all(vm);
	zvisor_vm_state_set(vm, ZVISOR_VM_DEFINED);
	return 0;
}

bool zvisor_vm_fault_request(const struct zvisor_vm *vm)
{
	struct zvisor_vm_data *data;
	k_spinlock_key_t key;
	bool latched = false;

	if (vm == NULL || vm->data == NULL) {
		return false;
	}
	data = vm->data;
	key = k_spin_lock(&data->lock);
	if (data->state == ZVISOR_VM_RUNNING && !data->fault_pending) {
		data->fault_pending = true;
		(void)k_event_post(&data->fault_event, BIT(0));
		data->power_action = ZVISOR_VM_POWER_NONE;
		data->stop_requested = true;
		for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
			vm->config->vcpus[i].data->stop_requested = true;
		}
		latched = true;
	}
	k_spin_unlock(&data->lock, key);
	if (latched) {
		zvisor_arch_vm_stop_notify(vm);
	}
	return latched;
}

static int vm_drain_locked(const struct zvisor_vm *vm, k_timepoint_t deadline)
{
	k_spinlock_key_t key;
	bool timed_out = false;
	int ret;

	for (;;) {
		bool idle;

		key = k_spin_lock(&vm->data->lock);
		idle = vm->data->active_ops == 0U;
		for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
			idle = idle && !vm->config->vcpus[i].data->executing;
		}
		k_spin_unlock(&vm->data->lock, key);
		if (idle) {
			break;
		}
		/* The last operation may have released the lock but not yet signalled. */
		if (timed_out) {
			return -ETIMEDOUT;
		}
		timed_out = k_sem_take(&vm->data->ops_drained,
				       sys_timepoint_timeout(deadline)) != 0;
	}
	ret = zvisor_vcpu_threads_stop(vm, sys_timepoint_timeout(deadline));
	if (ret != 0) {
		return ret;
	}
	key = k_spin_lock(&vm->data->lock);
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		vm->config->vcpus[i].data->starting = false;
	}
	k_spin_unlock(&vm->data->lock, key);
	ret = zvisor_arch_vm_stop_timeout(vm, deadline);
	if (ret != 0) {
		return ret;
	}
	key = k_spin_lock(&vm->data->lock);
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		struct zvisor_vcpu_data *data = vm->config->vcpus[i].data;

		data->state = ZVISOR_VCPU_OFFLINE;
		data->boot = (struct zvisor_vcpu_boot){0};
	}
	k_spin_unlock(&vm->data->lock, key);
	return 0;
}

static int vm_fault_finish_timeout(const struct zvisor_vm *vm,
				   k_timepoint_t deadline)
{
	k_spinlock_key_t key;
	bool pending;
	int ret;

	if (vm == NULL || vm->data == NULL) {
		return 0;
	}
	key = k_spin_lock(&vm->data->lock);
	pending = vm->data->fault_pending &&
		  vm->data->state == ZVISOR_VM_RUNNING;
	k_spin_unlock(&vm->data->lock, key);
	if (!pending) {
		return 0;
	}
	if (sys_timepoint_expired(deadline)) {
		return -ETIMEDOUT;
	}
	ret = vm_drain_locked(vm, deadline);
	if (ret != 0) {
		LOG_ERR("vm%" PRIu32 ": fault quiescence failed (%d)", vm->config->id, ret);
		return ret;
	}
	key = k_spin_lock(&vm->data->lock);
	vm->data->state = ZVISOR_VM_FAULTED;
	vm->data->stop_requested = false;
	vm->data->fault_pending = true;
	(void)k_event_post(&vm->data->fault_event, BIT(0));
	k_spin_unlock(&vm->data->lock, key);
	LOG_DBG("vm%" PRIu32 ": fault published after quiescence", vm->config->id);
	return 0;
}

int zvisor_vm_fault_finish(const struct zvisor_vm *vm)
{
	return vm_fault_finish_timeout(
		vm, sys_timepoint_calc(K_MSEC(CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS)));
}

static enum zvisor_vm_power_action vm_power_pending(const struct zvisor_vm *vm)
{
	struct zvisor_vm_data *data = vm->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	enum zvisor_vm_power_action action = ZVISOR_VM_POWER_NONE;

	if (data->state == ZVISOR_VM_RUNNING && !data->fault_pending) {
		action = data->power_action;
	}
	k_spin_unlock(&data->lock, key);
	return action;
}

static void vm_control_release(const struct zvisor_vm *vm)
{
	(void)k_mutex_unlock(&vm->data->control_mutex);
	/* A parked boot vCPU cannot block on an owner that may join it. */
	if (vm_power_pending(vm) != ZVISOR_VM_POWER_NONE) {
		zvisor_vcpu_wake(vm->config->boot.vcpu);
	}
}

void zvisor_vm_fault_try_finish(const struct zvisor_vm *vm, k_timepoint_t deadline)
{
	if (!zvisor_vm_fault_pending(vm) ||
	    zvisor_vm_state_get(vm) != ZVISOR_VM_RUNNING) {
		return;
	}
	/*
	 * Fault quiescence consumes the caller's deadline. An expired deadline
	 * defers the work to the next lifecycle transaction instead of sleeping
	 * for a second full stop timeout.
	 */
	if (sys_timepoint_expired(deadline)) {
		return;
	}
	if (k_mutex_lock(&vm->data->control_mutex, K_NO_WAIT) != 0) {
		return;
	}
	(void)vm_fault_finish_timeout(vm, deadline);
	vm_control_release(vm);
}

static void vm_control_unlock(const struct zvisor_vm *vm, k_timepoint_t deadline)
{
	vm_control_release(vm);
	zvisor_vm_fault_try_finish(vm, deadline);
}

static int vm_stop_until(const struct zvisor_vm *vm, k_timepoint_t deadline)
{
	enum zvisor_vm_state state = zvisor_vm_state_get(vm);
	k_spinlock_key_t key;
	bool faulted;
	int ret;

	if (state == ZVISOR_VM_DEFINED || state == ZVISOR_VM_READY ||
	    state == ZVISOR_VM_STOPPED) {
		return 0;
	}

	key = k_spin_lock(&vm->data->lock);
	vm->data->stop_requested = true;
	for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
		vm->config->vcpus[i].data->stop_requested = true;
	}
	k_spin_unlock(&vm->data->lock, key);

	zvisor_vcpu_threads_stop_request(vm);
	ret = vm_drain_locked(vm, deadline);
	if (ret != 0) {
		return ret;
	}
	key = k_spin_lock(&vm->data->lock);
	faulted = vm->data->fault_pending ||
		  vm->data->state == ZVISOR_VM_FAULTED;
	vm->data->state = faulted ? ZVISOR_VM_FAULTED : ZVISOR_VM_STOPPED;
	vm->data->fault_pending = faulted;
	if (faulted) {
		(void)k_event_post(&vm->data->fault_event, BIT(0));
	}
	vm->data->stop_requested = false;
	vm->data->power_action = ZVISOR_VM_POWER_NONE;
	k_spin_unlock(&vm->data->lock, key);
	LOG_INF("%s: vm%" PRIu32, faulted ? "VM faulted" : "VM stopped",
		vm->config->id);

	return 0;
}

static int vm_stop_locked(const struct zvisor_vm *vm)
{
	return vm_stop_until(vm, sys_timepoint_calc(K_MSEC(CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS)));
}

static int vm_rebuild_locked(const struct zvisor_vm *vm)
{
	int ret;

	ret = zvisor_arch_vm_reset(vm);
	if (ret != 0) {
		return ret;
	}
	ret = zvisor_private_ram_clear(vm);
	if (ret != 0) {
		return ret;
	}
	ret = zvisor_payload_load(vm, zvisor_arch_payload_copy);
	if (ret != 0) {
		return ret;
	}
	zvisor_vdev_reset_all(vm);
	vcpus_reset(vm);
	return zvisor_vcpu_threads_ensure(vm);
}

static int vm_reset_locked(const struct zvisor_vm *vm)
{
	enum zvisor_vm_state state = zvisor_vm_state_get(vm);
	int ret;

	if (state == ZVISOR_VM_DEFINED) {
		return -EACCES;
	}
	ret = vm_stop_locked(vm);
	if (ret != 0) {
		return ret;
	}

	ret = vm_rebuild_locked(vm);
	if (ret != 0) {
		zvisor_vm_state_set(vm, ZVISOR_VM_FAULTED);
		return ret;
	}
	zvisor_vm_state_set(vm, ZVISOR_VM_READY);

	LOG_INF("VM reset: vm%" PRIu32, vm->config->id);
	return 0;
}

static int vm_stop_request_locked(const struct zvisor_vm *vm)
{
	if (zvisor_vm_state_get(vm) == ZVISOR_VM_FAULTED) {
		return -EIO;
	}
	return vm_stop_locked(vm);
}

const char *zvisor_vm_state_str(enum zvisor_vm_state state)
{
	switch (state) {
	case ZVISOR_VM_DEFINED:
		return "DEFINED";
	case ZVISOR_VM_READY:
		return "READY";
	case ZVISOR_VM_RUNNING:
		return "RUNNING";
	case ZVISOR_VM_STOPPED:
		return "STOPPED";
	case ZVISOR_VM_FAULTED:
		return "FAULTED";
	default:
		return "UNKNOWN";
	}
}

static int vm_start_locked(const struct zvisor_vm *vm)
{
	enum zvisor_vm_state state = zvisor_vm_state_get(vm);
	int ret;
	int cleanup;

	if (state == ZVISOR_VM_DEFINED) {
		return -EACCES;
	}
	if (state == ZVISOR_VM_RUNNING) {
		return -EALREADY;
	}
	if (state == ZVISOR_VM_STOPPED) {
		ret = vm_rebuild_locked(vm);
		if (ret != 0) {
			return ret;
		}
	}
	ret = zvisor_vcpu_threads_start(vm);
	if (!zvisor_vm_fault_pending(vm)) {
		return ret;
	}
	cleanup = zvisor_vm_fault_finish(vm);
	if (cleanup != 0) {
		return cleanup;
	}
	return ret != 0 ? ret : -ECANCELED;
}

bool zvisor_vm_power_request(const struct zvisor_vm *vm,
			     enum zvisor_vm_power_action action)
{
	struct zvisor_vm_data *data;
	k_spinlock_key_t key;
	bool latched = false;

	if (vm == NULL || vm->data == NULL ||
	    (action != ZVISOR_VM_POWER_OFF && action != ZVISOR_VM_POWER_RESET)) {
		return false;
	}
	data = vm->data;
	key = k_spin_lock(&data->lock);
	if (data->state == ZVISOR_VM_RUNNING && !data->stop_requested &&
	    !data->fault_pending && data->power_action == ZVISOR_VM_POWER_NONE) {
		data->power_action = action;
		data->power_deadline =
			sys_timepoint_calc(K_MSEC(CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS));
		k_timer_start(&data->power_timer, sys_timepoint_timeout(data->power_deadline),
			      K_NO_WAIT);
		data->stop_requested = true;
		for (size_t i = 0U; i < vm->config->vcpu_count; i++) {
			vm->config->vcpus[i].data->stop_requested = true;
		}
		latched = true;
	}
	k_spin_unlock(&data->lock, key);
	if (latched) {
		zvisor_vcpu_threads_stop_request(vm);
	}
	return latched;
}

bool zvisor_vm_power_finish(const struct zvisor_vm *vm)
{
	struct zvisor_vm_data *data = vm->data;
	enum zvisor_vm_power_action action;
	k_timepoint_t deadline;
	k_spinlock_key_t key;
	int ret;

	if (vm_power_pending(vm) == ZVISOR_VM_POWER_NONE) {
		/* A handoff timeout can precede the boot vCPU reaching its park point. */
		zvisor_vm_fault_try_finish(vm,
			sys_timepoint_calc(K_MSEC(CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS)));
		return true;
	}
	if (k_mutex_lock(&vm->data->control_mutex, K_NO_WAIT) != 0) {
		return false;
	}

	/* Claim the request and its remaining budget atomically with timer expiry. */
	key = k_spin_lock(&data->lock);
	power_expire_locked(data);
	action = data->power_action;
	deadline = data->power_deadline;
	data->power_action = ZVISOR_VM_POWER_NONE;
	k_spin_unlock(&data->lock, key);
	if (action != ZVISOR_VM_POWER_NONE) {
		k_timer_stop(&data->power_timer);
		LOG_INF("vm%" PRIu32 ": Guest requested %s", vm->config->id,
			action == ZVISOR_VM_POWER_RESET ? "SYSTEM_RESET" : "SYSTEM_OFF");
		ret = vm_stop_until(vm, deadline);
		/* Starting from STOPPED rebuilds the VM. A concurrent fault takes precedence. */
		if (ret == 0 && action == ZVISOR_VM_POWER_RESET &&
		    zvisor_vm_state_get(vm) == ZVISOR_VM_STOPPED) {
			ret = vm_start_locked(vm);
		}
		if (ret != 0) {
			LOG_ERR("vm%" PRIu32 ": Guest power transition failed (%d)",
				vm->config->id, ret);
			if (zvisor_vm_state_get(vm) == ZVISOR_VM_RUNNING) {
				(void)zvisor_vm_fault_request(vm);
			} else {
				zvisor_vm_state_set(vm, ZVISOR_VM_FAULTED);
			}
		}
	}

	vm_control_unlock(
		vm, sys_timepoint_calc(K_MSEC(CONFIG_ZVISOR_VCPU_STOP_TIMEOUT_MS)));
	return true;
}

int zvisor_vm_start(const struct zvisor_vm *vm)
{
	return vm_control(vm, vm_start_locked, "start");
}

int zvisor_vm_stop(const struct zvisor_vm *vm)
{
	return vm_control(vm, vm_stop_request_locked, "stop");
}

int zvisor_vm_reset(const struct zvisor_vm *vm)
{
	return vm_control(vm, vm_reset_locked, "reset");
}

int zvisor_vm_destroy(const struct zvisor_vm *vm)
{
	return vm_control(vm, vm_destroy_locked, "destroy");
}
