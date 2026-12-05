/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/barrier.h>

#include "device_status.h"

#define PL031_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(arm_pl031)
#define PL031_BASE DT_REG_ADDR(PL031_NODE)
#define PL031_IRQ  DT_IRQN(PL031_NODE)
#define PL031_PRIO DT_IRQ(PL031_NODE, priority)

#define PL031_DR       0x000U
#define PL031_MR       0x004U
#define PL031_CR       0x00cU
#define PL031_IMSC     0x010U
#define PL031_ICR      0x01cU
#define PL031_PERIPHID 0xfe0U

#define PL031_PID_MASK     0x000fffffU
#define PL031_EXPECTED_PID 0x00041031U

static K_SEM_DEFINE(alarm_sem, 0, 1);
static atomic_t alarm_irqs;

static void pl031_isr(const void *arg)
{
	uintptr_t base = (uintptr_t)arg;

	sys_write32(1U, base + PL031_ICR);
	sys_write32(0U, base + PL031_IMSC);
	(void)atomic_inc(&alarm_irqs);
	k_sem_give(&alarm_sem);
}

int main(void)
{
	uintptr_t status_addr = DT_REG_ADDR(DT_CHOSEN(zephyr_sram)) + DEVICE_STATUS_OFFSET;
	volatile struct device_sample_status *status =
		(volatile struct device_sample_status *)status_addr;
	uint32_t pid = 0U;
	uint32_t now;
	int ret = 0;

	status->magic = 0U;
	status->err = 0;
	barrier_dmem_fence_full();

	for (uint32_t i = 0U; i < 4U; i++) {
		pid |= (sys_read32(PL031_BASE + PL031_PERIPHID + (i * 4U)) & 0xffU) << (i * 8U);
	}
	status->periph_id = pid;
	if ((pid & PL031_PID_MASK) != PL031_EXPECTED_PID) {
		ret = -ENODEV;
		goto publish;
	}

	sys_write32(1U, PL031_BASE + PL031_CR);
	sys_write32(0U, PL031_BASE + PL031_IMSC);
	sys_write32(1U, PL031_BASE + PL031_ICR);

	IRQ_CONNECT(PL031_IRQ, PL031_PRIO, pl031_isr, (const void *)PL031_BASE, 0);
	irq_enable(PL031_IRQ);

	now = sys_read32(PL031_BASE + PL031_DR);
	sys_write32(now + 1U, PL031_BASE + PL031_MR);
	sys_write32(1U, PL031_BASE + PL031_IMSC);

	if (k_sem_take(&alarm_sem, K_SECONDS(5)) != 0) {
		ret = -ETIMEDOUT;
		goto publish;
	}

	status->metric = (uint32_t)atomic_get(&alarm_irqs);

publish:
	status->err = ret;
	barrier_dmem_fence_full();
	status->magic = DEVICE_STATUS_MAGIC;
	barrier_dmem_fence_full();

	for (;;) {
		k_msleep(100);
	}
}
