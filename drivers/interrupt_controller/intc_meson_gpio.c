/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_g12a_gpio_intc

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/drivers/interrupt_controller/intc_meson_gpio.h>
#include <zephyr/dt-bindings/interrupt-controller/arm-gic.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

LOG_MODULE_REGISTER(intc_meson_gpio, CONFIG_INTC_LOG_LEVEL);

#define MESON_IRQ_CHANNELS   8
#define MESON_IRQ_SOURCES    100U
#define MESON_IRQ_EDGE_POL   0x00U
#define MESON_IRQ_PIN_SEL    0x04U
#define MESON_IRQ_FILTER_SEL 0x0cU

struct meson_gpio_intc_config {
	DEVICE_MMIO_ROM;
	uint32_t irqs[MESON_IRQ_CHANNELS];
	uint32_t priorities[MESON_IRQ_CHANNELS];
};

struct meson_gpio_irq_channel {
	const struct device *port;
	meson_gpio_intc_callback_t callback;
	uint32_t source;
	bool enabled;
};

struct meson_gpio_intc_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
	struct meson_gpio_irq_channel channels[MESON_IRQ_CHANNELS];
};

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1,
	     "Only one GPIO interrupt controller is supported");
BUILD_ASSERT(DT_NUM_IRQS(DT_DRV_INST(0)) == MESON_IRQ_CHANNELS,
	     "Meson GPIO interrupt controller requires eight GIC interrupts");
BUILD_ASSERT((size_t)DT_INST_REG_SIZE(0) >= (MESON_IRQ_FILTER_SEL + sizeof(uint32_t)),
	     "Meson GPIO interrupt register block is too small");

static void meson_gpio_intc_isr(const void *arg)
{
	const struct device *dev = DEVICE_DT_INST_GET(0);
	struct meson_gpio_intc_data *data = dev->data;
	uint32_t index = (uint32_t)POINTER_TO_UINT(arg);

	if (index >= ARRAY_SIZE(data->channels)) {
		return;
	}

	k_spinlock_key_t key = k_spin_lock(&data->lock);
	struct meson_gpio_irq_channel channel = data->channels[index];

	k_spin_unlock(&data->lock, key);

	if (channel.enabled && (channel.callback != NULL)) {
		channel.callback(channel.port, channel.source);
	}
}

/* Complete posted writes before clearing pending interrupts at the GIC. */
static void meson_gpio_intc_sync(mm_reg_t base)
{
	(void)sys_read32(base + MESON_IRQ_EDGE_POL);
	barrier_dsync_fence_full();
}

static void meson_gpio_intc_route(const struct device *dev, uint32_t index, uint32_t source,
				  enum gpio_int_mode mode, bool falling_or_low)
{
	const struct meson_gpio_intc_config *config = dev->config;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t offset = MESON_IRQ_PIN_SEL + ((index / 4U) * 4U);
	mm_reg_t select = base + (mm_reg_t)offset;
	uint32_t shift = (index % 4U) * 8U;
	uint32_t polarity = (uint32_t)BIT(index + 16U);
	uint32_t edge = (uint32_t)BIT(index);
	uint32_t val;

	val = sys_read32(select);
	sys_write32((val & ~(0xffU << shift)) | ((source & 0xffU) << shift), select);

	val = sys_read32(base + MESON_IRQ_EDGE_POL) & ~(edge | polarity);
	if (mode == GPIO_INT_MODE_EDGE) {
		val |= edge;
	}
	if (falling_or_low) {
		val |= polarity;
	}
	sys_write32(val, base + MESON_IRQ_EDGE_POL);
	meson_gpio_intc_sync(base);

	arm_gic_irq_set_priority(config->irqs[index], config->priorities[index],
				 (mode == GPIO_INT_MODE_EDGE) ? (uint32_t)IRQ_TYPE_EDGE
							      : (uint32_t)IRQ_TYPE_LEVEL);
}

int meson_gpio_intc_configure(const struct device *dev, uint32_t source, enum gpio_int_mode mode,
			      enum gpio_int_trig trig, const struct device *port,
			      meson_gpio_intc_callback_t callback)
{
	const struct meson_gpio_intc_config *config;
	struct meson_gpio_intc_data *data;
	uint32_t owned = 0U;
	uint32_t available = 0U;
	uint32_t required = 0U;
	int ret = 0;
	k_spinlock_key_t key;

	if ((dev == NULL) || (port == NULL) || (source >= MESON_IRQ_SOURCES)) {
		return -EINVAL;
	}
	if (!device_is_ready(dev)) {
		LOG_ERR_DEVICE_NOT_READY(dev);
		return -ENODEV;
	}

	switch (mode) {
	case GPIO_INT_MODE_EDGE:
	case GPIO_INT_MODE_LEVEL:
		if (callback == NULL) {
			return -EINVAL;
		}
		if ((trig == GPIO_INT_TRIG_HIGH) || (trig == GPIO_INT_TRIG_LOW)) {
			required = 1U;
		} else if ((mode == GPIO_INT_MODE_EDGE) && (trig == GPIO_INT_TRIG_BOTH)) {
			/* Each channel can detect only one edge. */
			required = 2U;
		} else {
			return -ENOTSUP;
		}
		break;
	case GPIO_INT_MODE_DISABLED:
#ifdef CONFIG_GPIO_ENABLE_DISABLE_INTERRUPT
	case GPIO_INT_MODE_ENABLE_ONLY:
	case GPIO_INT_MODE_DISABLE_ONLY:
#endif /* CONFIG_GPIO_ENABLE_DISABLE_INTERRUPT */
		break;
	default:
		return -ENOTSUP;
	}

	config = dev->config;
	data = dev->data;
	key = k_spin_lock(&data->lock);
	for (uint32_t i = 0U; i < ARRAY_SIZE(data->channels); i++) {
		const struct meson_gpio_irq_channel *channel = &data->channels[i];

		if (channel->port == NULL) {
			available |= (uint32_t)BIT(i);
			continue;
		}
		if (channel->source == source) {
			if (channel->port != port) {
				ret = -EBUSY;
				goto out;
			}
			owned |= (uint32_t)BIT(i);
		}
	}

#ifdef CONFIG_GPIO_ENABLE_DISABLE_INTERRUPT
	if ((mode == GPIO_INT_MODE_ENABLE_ONLY) || (mode == GPIO_INT_MODE_DISABLE_ONLY)) {
		for (uint32_t i = 0U; i < ARRAY_SIZE(data->channels); i++) {
			if ((owned & (uint32_t)BIT(i)) != 0U) {
				data->channels[i].enabled = (mode == GPIO_INT_MODE_ENABLE_ONLY);
				if (data->channels[i].enabled) {
					irq_enable(config->irqs[i]);
				} else {
					irq_disable(config->irqs[i]);
				}
			}
		}
		goto out;
	}
#endif /* CONFIG_GPIO_ENABLE_DISABLE_INTERRUPT */

	available |= owned;
	if (sys_count_bits(&available, sizeof(available)) < required) {
		ret = -EBUSY;
		goto out;
	}

	for (uint32_t i = 0U; i < ARRAY_SIZE(data->channels); i++) {
		if ((owned & (uint32_t)BIT(i)) != 0U) {
			irq_disable(config->irqs[i]);
			k_irq_clear_pending(config->irqs[i]);
			data->channels[i] = (struct meson_gpio_irq_channel){0};
		}
	}

	for (uint32_t i = 0U; (i < ARRAY_SIZE(data->channels)) && (required > 0U); i++) {
		if ((available & (uint32_t)BIT(i)) == 0U) {
			continue;
		}

		meson_gpio_intc_route(dev, i, source, mode,
				      (trig == GPIO_INT_TRIG_LOW) || (required == 2U));
		data->channels[i] = (struct meson_gpio_irq_channel){
			.port = port,
			.callback = callback,
			.source = source,
			.enabled = true,
		};
		k_irq_clear_pending(config->irqs[i]);
		irq_enable(config->irqs[i]);
		required--;
	}
out:
	k_spin_unlock(&data->lock, key);
	return ret;
}

#define MESON_IRQ_CONNECT(index, unused)                                                           \
	do {                                                                                       \
		IRQ_CONNECT(DT_INST_IRQN_BY_IDX(0, index), DT_INST_IRQ_BY_IDX(0, index, priority), \
			    meson_gpio_intc_isr, UINT_TO_POINTER(index),                           \
			    DT_INST_IRQ_BY_IDX(0, index, flags));                                  \
	} while (false)

static int meson_gpio_intc_init(const struct device *dev)
{
	const struct meson_gpio_intc_config *config = dev->config;
	mm_reg_t base;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);

	/* IRQ_CONNECT programs the GIC trigger type, which requires a disabled SPI. */
	for (uint32_t i = 0U; i < ARRAY_SIZE(config->irqs); i++) {
		irq_disable(config->irqs[i]);
	}
	LISTIFY(MESON_IRQ_CHANNELS, MESON_IRQ_CONNECT, (;), 0);

	sys_write32(0U, base + MESON_IRQ_EDGE_POL);
	sys_write32(0U, base + MESON_IRQ_PIN_SEL);
	sys_write32(0U, base + MESON_IRQ_PIN_SEL + 4U);
	sys_write32(0U, base + MESON_IRQ_FILTER_SEL);
	meson_gpio_intc_sync(base);

	for (uint32_t i = 0U; i < ARRAY_SIZE(config->irqs); i++) {
		k_irq_clear_pending(config->irqs[i]);
	}

	return 0;
}

#define MESON_IRQ_NUMBER(index, unused)   ((uint32_t)DT_INST_IRQN_BY_IDX(0, index))
#define MESON_IRQ_PRIORITY(index, unused) ((uint32_t)DT_INST_IRQ_BY_IDX(0, index, priority))

#define MESON_IRQ_NUMBERS    LISTIFY(MESON_IRQ_CHANNELS, MESON_IRQ_NUMBER, (,), 0)
#define MESON_IRQ_PRIORITIES LISTIFY(MESON_IRQ_CHANNELS, MESON_IRQ_PRIORITY, (,), 0)

static const struct meson_gpio_intc_config meson_intc_config = {
	DEVICE_MMIO_ROM_INIT(DT_DRV_INST(0)),
	.irqs = {MESON_IRQ_NUMBERS},
	.priorities = {MESON_IRQ_PRIORITIES},
};

static struct meson_gpio_intc_data meson_intc_data;

DEVICE_DT_INST_DEFINE(0, meson_gpio_intc_init, NULL, &meson_intc_data, &meson_intc_config,
		      PRE_KERNEL_1, CONFIG_INTC_INIT_PRIORITY, NULL);
