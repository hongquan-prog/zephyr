/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_g12a_gpio_bank

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>
#ifdef CONFIG_INTC_MESON_GPIO
#include <zephyr/drivers/interrupt_controller/intc_meson_gpio.h>
#endif /* CONFIG_INTC_MESON_GPIO */
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/dt-bindings/pinctrl/amlogic-meson-g12a-pinctrl.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#ifdef CONFIG_INTC_MESON_GPIO
#include <zephyr/sys/slist.h>
#endif /* CONFIG_INTC_MESON_GPIO */
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

LOG_MODULE_REGISTER(gpio_meson, CONFIG_GPIO_LOG_LEVEL);

BUILD_ASSERT(IS_ENABLED(CONFIG_PINCTRL_MESON), "Meson GPIO requires the Meson pin controller");
BUILD_ASSERT(CONFIG_GPIO_INIT_PRIORITY > 0, "GPIO must initialize after pinctrl");
#ifdef CONFIG_INTC_MESON_GPIO
BUILD_ASSERT(CONFIG_GPIO_INIT_PRIORITY >= CONFIG_INTC_INIT_PRIORITY,
	     "GPIO cannot initialize before its interrupt controller");
#endif /* CONFIG_INTC_MESON_GPIO */

struct meson_gpio_domain_config {
	uintptr_t addr;
	size_t size;
};

struct meson_gpio_domain_data {
	mm_reg_t base;
	struct k_spinlock lock;
};

#define MESON_GPIO_AO_OUT        4U
#define MESON_GPIO_AO_OUT_OFFSET (MESON_GPIO_AO_OUT * sizeof(uint32_t))

/* Register offsets are in 32-bit words. */
struct meson_gpio_bank_regs {
	uint8_t dir;
	uint8_t out;
	uint8_t in;
	uint8_t shift;
	uint8_t irq_base;
};

static const struct meson_gpio_bank_regs meson_gpio_banks[MESON_G12A_BANK_X + 1U] = {
	[MESON_G12A_BANK_AO] = {.out = MESON_GPIO_AO_OUT, .in = 1U, .shift = 0U, .irq_base = 0U},
	[MESON_G12A_BANK_E] = {.out = MESON_GPIO_AO_OUT, .in = 1U, .shift = 16U, .irq_base = 97U},
	[MESON_G12A_BANK_Z] = {.dir = 12U, .out = 13U, .in = 14U, .irq_base = 12U},
	[MESON_G12A_BANK_H] = {.dir = 9U, .out = 10U, .in = 11U, .irq_base = 28U},
	[MESON_G12A_BANK_BOOT] = {.dir = 0U, .out = 1U, .in = 2U, .irq_base = 37U},
	[MESON_G12A_BANK_C] = {.dir = 3U, .out = 4U, .in = 5U, .irq_base = 53U},
	[MESON_G12A_BANK_A] = {.dir = 16U, .out = 17U, .in = 18U, .irq_base = 61U},
	[MESON_G12A_BANK_X] = {.dir = 6U, .out = 7U, .in = 8U, .irq_base = 77U},
};

struct meson_gpio_config {
	struct gpio_driver_config common;
	const struct device *domain;
#ifdef CONFIG_INTC_MESON_GPIO
	const struct device *intc;
#endif /* CONFIG_INTC_MESON_GPIO */
	uint8_t bank;
};

struct meson_gpio_data {
	struct gpio_driver_data common;
#ifdef CONFIG_INTC_MESON_GPIO
	sys_slist_t callbacks;
#endif /* CONFIG_INTC_MESON_GPIO */
};

BUILD_ASSERT(offsetof(struct meson_gpio_config, common) == 0U, "GPIO config must be first");
BUILD_ASSERT(offsetof(struct meson_gpio_data, common) == 0U, "GPIO data must be first");

static inline mm_reg_t meson_gpio_reg(const struct meson_gpio_config *config, uint8_t word)
{
	const struct meson_gpio_domain_data *domain = config->domain->data;
	uint32_t offset = (uint32_t)word * 4U;

	return domain->base + (mm_reg_t)offset;
}

static uint32_t meson_gpio_update(mm_reg_t addr, uint32_t mask, uint32_t value)
{
	uint32_t old = sys_read32(addr);

	sys_write32((old & ~mask) | (value & mask), addr);
	return old;
}

static int meson_gpio_pin_configure(const struct device *dev, gpio_pin_t pin, gpio_flags_t flags)
{
	const struct meson_gpio_config *config = dev->config;
	const struct meson_gpio_bank_regs *bank = &meson_gpio_banks[config->bank];
	struct meson_gpio_domain_data *domain = config->domain->data;
	gpio_flags_t init = flags & (GPIO_OUTPUT_INIT_HIGH | GPIO_OUTPUT_INIT_LOW);
	mm_reg_t dir = meson_gpio_reg(config, bank->dir);
	mm_reg_t out = meson_gpio_reg(config, bank->out);
	uint32_t old_out = 0U;
	uint32_t old_dir;
	uint32_t bit;
	pinctrl_soc_pin_t pad = {
		.pinmux = meson_g12a_pinmux(config->bank, pin, 0U),
		.bias = MESON_PINCTRL_BIAS_DISABLE,
		.drive = MESON_PINCTRL_DRIVE_UNCHANGED,
	};
	k_spinlock_key_t key;
	int ret;

	if (!gpio_port_pin_is_supported(config->common.port_pin_mask, pin)) {
		return -EINVAL;
	}

	if (((flags & GPIO_SINGLE_ENDED) != 0U) || ((flags & GPIO_DIR_MASK) == GPIO_DIR_MASK) ||
	    ((flags & GPIO_DIR_MASK) == GPIO_DISCONNECTED)) {
		return -ENOTSUP;
	}

	switch (flags & (GPIO_PULL_UP | GPIO_PULL_DOWN)) {
	case GPIO_PULL_UP:
		pad.bias = MESON_PINCTRL_BIAS_PULL_UP;
		break;
	case GPIO_PULL_DOWN:
		pad.bias = MESON_PINCTRL_BIAS_PULL_DOWN;
		break;
	case 0U:
		break;
	default:
		return -EINVAL;
	}

	if ((init != 0U) && (((flags & GPIO_OUTPUT) == 0U) ||
			     (init == (GPIO_OUTPUT_INIT_HIGH | GPIO_OUTPUT_INIT_LOW)))) {
		return -EINVAL;
	}

	bit = (uint32_t)BIT((uint32_t)pin + bank->shift);
	key = k_spin_lock(&domain->lock);

	/* Prepare the latch and direction before the mux exposes the GPIO driver. */
	if (init != 0U) {
		old_out = meson_gpio_update(out, bit, (init == GPIO_OUTPUT_INIT_HIGH) ? bit : 0U);
	}
	old_dir = meson_gpio_update(dir, bit, ((flags & GPIO_INPUT) != 0U) ? bit : 0U);
	k_spin_unlock(&domain->lock, key);

	ret = pinctrl_configure_pins(&pad, 1U, PINCTRL_REG_NONE);
	if (ret != 0) {
		/* Other pins may have changed while pinctrl configured the pad. */
		key = k_spin_lock(&domain->lock);
		(void)meson_gpio_update(dir, bit, old_dir);
		if (init != 0U) {
			(void)meson_gpio_update(out, bit, old_out);
		}
		k_spin_unlock(&domain->lock, key);
	}
	return ret;
}

static int meson_gpio_port_get_raw(const struct device *dev, gpio_port_value_t *value)
{
	const struct meson_gpio_config *config = dev->config;
	const struct meson_gpio_bank_regs *bank = &meson_gpio_banks[config->bank];

	if (value == NULL) {
		return -EINVAL;
	}

	*value = (sys_read32(meson_gpio_reg(config, bank->in)) >> bank->shift) &
		 config->common.port_pin_mask;
	return 0;
}

static int meson_gpio_port_set_masked_raw(const struct device *dev, gpio_port_pins_t mask,
					  gpio_port_value_t value)
{
	const struct meson_gpio_config *config = dev->config;
	const struct meson_gpio_bank_regs *bank = &meson_gpio_banks[config->bank];
	struct meson_gpio_domain_data *domain = config->domain->data;
	k_spinlock_key_t key = k_spin_lock(&domain->lock);

	mask &= config->common.port_pin_mask;
	(void)meson_gpio_update(meson_gpio_reg(config, bank->out), mask << bank->shift,
				(value & mask) << bank->shift);
	k_spin_unlock(&domain->lock, key);
	return 0;
}

static int meson_gpio_port_set_bits_raw(const struct device *dev, gpio_port_pins_t mask)
{
	return meson_gpio_port_set_masked_raw(dev, mask, mask);
}

static int meson_gpio_port_clear_bits_raw(const struct device *dev, gpio_port_pins_t mask)
{
	return meson_gpio_port_set_masked_raw(dev, mask, 0U);
}

static int meson_gpio_port_toggle_bits(const struct device *dev, gpio_port_pins_t mask)
{
	const struct meson_gpio_config *config = dev->config;
	const struct meson_gpio_bank_regs *bank = &meson_gpio_banks[config->bank];
	struct meson_gpio_domain_data *domain = config->domain->data;
	mm_reg_t addr = meson_gpio_reg(config, bank->out);
	k_spinlock_key_t key = k_spin_lock(&domain->lock);

	sys_write32(sys_read32(addr) ^ ((mask & config->common.port_pin_mask) << bank->shift),
		    addr);
	k_spin_unlock(&domain->lock, key);
	return 0;
}

#ifdef CONFIG_GPIO_GET_DIRECTION
static int meson_gpio_port_get_direction(const struct device *dev, gpio_port_pins_t map,
					 gpio_port_pins_t *inputs, gpio_port_pins_t *outputs)
{
	const struct meson_gpio_config *config = dev->config;
	const struct meson_gpio_bank_regs *bank = &meson_gpio_banks[config->bank];
	uint32_t dir = sys_read32(meson_gpio_reg(config, bank->dir)) >> bank->shift;

	map &= config->common.port_pin_mask;
	if (inputs != NULL) {
		*inputs = dir & map;
	}
	if (outputs != NULL) {
		*outputs = ~dir & map;
	}
	return 0;
}
#endif /* CONFIG_GPIO_GET_DIRECTION */

#ifdef CONFIG_INTC_MESON_GPIO
static void meson_gpio_interrupt(const struct device *port, uint32_t source)
{
	const struct meson_gpio_config *config = port->config;
	struct meson_gpio_data *data = port->data;
	const struct meson_gpio_bank_regs *bank = &meson_gpio_banks[config->bank];
	uint32_t pin;

	if (source < bank->irq_base) {
		return;
	}
	pin = source - bank->irq_base;
	if ((pin > UINT8_MAX) ||
	    !gpio_port_pin_is_supported(config->common.port_pin_mask, (gpio_pin_t)pin)) {
		return;
	}

	/* A callback can remove itself, so dispatch without the domain lock. */
	gpio_fire_callbacks(&data->callbacks, port, (gpio_port_pins_t)BIT(pin));
}

static int meson_gpio_pin_interrupt_configure(const struct device *dev, gpio_pin_t pin,
					      enum gpio_int_mode mode, enum gpio_int_trig trig)
{
	const struct meson_gpio_config *config = dev->config;
	const struct meson_gpio_bank_regs *bank = &meson_gpio_banks[config->bank];

	if (!gpio_port_pin_is_supported(config->common.port_pin_mask, pin)) {
		return -EINVAL;
	}
	if (config->intc == NULL) {
		return (mode == GPIO_INT_MODE_DISABLED) ? 0 : -ENOTSUP;
	}

	return meson_gpio_intc_configure(config->intc, (uint32_t)bank->irq_base + pin, mode, trig,
					 dev, meson_gpio_interrupt);
}

static int meson_gpio_manage_callback(const struct device *dev, struct gpio_callback *callback,
				      bool set)
{
	const struct meson_gpio_config *config = dev->config;
	struct meson_gpio_domain_data *domain = config->domain->data;
	struct meson_gpio_data *data = dev->data;
	k_spinlock_key_t key;
	int ret;

	if ((callback == NULL) || (callback->handler == NULL)) {
		return -EINVAL;
	}

	key = k_spin_lock(&domain->lock);
	ret = gpio_manage_callback(&data->callbacks, callback, set);
	k_spin_unlock(&domain->lock, key);
	return ret;
}
#endif /* CONFIG_INTC_MESON_GPIO */

static DEVICE_API(gpio, meson_gpio_api) = {
	.pin_configure = meson_gpio_pin_configure,
	.port_get_raw = meson_gpio_port_get_raw,
	.port_set_masked_raw = meson_gpio_port_set_masked_raw,
	.port_set_bits_raw = meson_gpio_port_set_bits_raw,
	.port_clear_bits_raw = meson_gpio_port_clear_bits_raw,
	.port_toggle_bits = meson_gpio_port_toggle_bits,
#ifdef CONFIG_GPIO_GET_DIRECTION
	.port_get_direction = meson_gpio_port_get_direction,
#endif /* CONFIG_GPIO_GET_DIRECTION */
#ifdef CONFIG_INTC_MESON_GPIO
	.pin_interrupt_configure = meson_gpio_pin_interrupt_configure,
	.manage_callback = meson_gpio_manage_callback,
#endif /* CONFIG_INTC_MESON_GPIO */
};

static int meson_gpio_domain_init(const struct device *dev)
{
	const struct meson_gpio_domain_config *config = dev->config;
	struct meson_gpio_domain_data *domain = dev->data;

	device_map(&domain->base, config->addr, config->size, K_MEM_CACHE_NONE);
	return 0;
}

/* AO output is four words after direction, with the pull registers in between. */
#define MESON_GPIO_CHECK_AO(node)                                                                  \
	BUILD_ASSERT(DT_NUM_REGS(node) == 2, DT_NODE_PATH(node) ": expected two AO ranges");       \
	BUILD_ASSERT((size_t)DT_REG_SIZE_BY_NAME(node, dir_in) >= 0x8U,                            \
		     DT_NODE_PATH(node) ": dir_in register range is too small");                   \
	BUILD_ASSERT(                                                                              \
		((size_t)DT_REG_SIZE_BY_NAME_OR(node, out, 0U) >= 0x4U) &&                         \
			((uintptr_t)DT_REG_ADDR_BY_NAME_OR(node, out, 0U) ==                       \
			 (uintptr_t)DT_REG_ADDR_BY_NAME(node, dir_in) + MESON_GPIO_AO_OUT_OFFSET), \
		DT_NODE_PATH(node) ": expected a 4-byte out register at offset 0x10")

#define MESON_GPIO_CHECK_PERIPHS(node)                                                             \
	BUILD_ASSERT((DT_NUM_REGS(node) == 1) && (DT_REG_HAS_NAME(node, gpio) != 0),               \
		     DT_NODE_PATH(node) ": expected a single register range named gpio");          \
	BUILD_ASSERT((size_t)DT_REG_SIZE(node) >= 0x4cU,                                           \
		     DT_NODE_PATH(node) ": GPIO register range is too small")

#define MESON_GPIO_CHECK_DOMAIN(node)                                                              \
	COND_CODE_1(DT_REG_HAS_NAME(node, dir_in), (MESON_GPIO_CHECK_AO(node)),                    \
		    (MESON_GPIO_CHECK_PERIPHS(node)))

/* Map the shared register page once for both AO ranges. */
#define MESON_GPIO_DOMAIN_SIZE(node)                                                               \
	COND_CODE_1(DT_REG_HAS_NAME(node, dir_in),                                                 \
		    (MESON_GPIO_AO_OUT_OFFSET + (size_t)DT_REG_SIZE_BY_NAME_OR(node, out, 0U)),    \
		    ((size_t)DT_REG_SIZE(node)))

#define MESON_GPIO_DOMAIN(node)                                                                    \
	MESON_GPIO_CHECK_DOMAIN(node);                                                             \
	static const struct meson_gpio_domain_config domain_config_##node = {                      \
		.addr = (uintptr_t)DT_REG_ADDR_BY_NAME_OR(node, dir_in, DT_REG_ADDR(node)),        \
		.size = MESON_GPIO_DOMAIN_SIZE(node),                                              \
	};                                                                                         \
	static struct meson_gpio_domain_data domain_data_##node;                                   \
	DEVICE_DT_DEFINE(node, meson_gpio_domain_init, NULL, &domain_data_##node,                  \
			 &domain_config_##node, PRE_KERNEL_1, CONFIG_GPIO_INIT_PRIORITY, NULL);

DT_FOREACH_STATUS_OKAY(amlogic_meson_g12a_gpio, MESON_GPIO_DOMAIN)

#define MESON_GPIO_PARENT(n)  DT_PARENT(DT_DRV_INST(n))
#define MESON_GPIO_PINCTRL(n) DT_PHANDLE(MESON_GPIO_PARENT(n), amlogic_pin_controller)
#define MESON_GPIO_BANK(n)    ((uint32_t)DT_INST_REG_ADDR(n))
#define MESON_GPIO_IS_AO(n)   (MESON_GPIO_BANK(n) <= MESON_G12A_BANK_E)
#define MESON_GPIO_PINCTRL_COMPAT(n)                                                               \
	COND_CODE_1(DT_REG_HAS_NAME(MESON_GPIO_PARENT(n), dir_in),                                 \
		    (MESON_PINCTRL_AOBUS_COMPAT), (MESON_PINCTRL_PERIPHS_COMPAT))

#ifdef CONFIG_INTC_MESON_GPIO
#define MESON_GPIO_INTC_INIT(n)                                                                    \
	.intc = COND_CODE_1(DT_NODE_HAS_PROP(MESON_GPIO_PARENT(n), amlogic_gpio_intc),             \
			    (DEVICE_DT_GET_OR_NULL(DT_PHANDLE(MESON_GPIO_PARENT(n),                \
							       amlogic_gpio_intc))),               \
			    (NULL)),
#else /* !CONFIG_INTC_MESON_GPIO */
#define MESON_GPIO_INTC_INIT(n)
#endif /* CONFIG_INTC_MESON_GPIO */

static int meson_gpio_init(const struct device *dev)
{
	const struct meson_gpio_config *config = dev->config;

	if (!device_is_ready(config->domain)) {
		LOG_ERR_DEVICE_NOT_READY(config->domain);
		return -ENODEV;
	}
	return 0;
}

#define MESON_GPIO_DEVICE(n)                                                                       \
	BUILD_ASSERT(MESON_GPIO_BANK(n) < ARRAY_SIZE(meson_gpio_banks), "Invalid GPIO bank");      \
	BUILD_ASSERT((uint32_t)DT_INST_PROP(n, ngpios) <=                                          \
			     MESON_G12A_BANK_SIZE(MESON_GPIO_BANK(n)),                             \
		     "Too many GPIO pins for bank");                                               \
	BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(MESON_GPIO_PARENT(n)), "GPIO domain is disabled");    \
	BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(MESON_GPIO_PINCTRL(n)),                               \
		     "Pin controller is disabled");                                                \
	BUILD_ASSERT(MESON_GPIO_IS_AO(n) == (DT_REG_HAS_NAME(MESON_GPIO_PARENT(n), dir_in) != 0),  \
		     "GPIO bank belongs to another GPIO domain");                                  \
	BUILD_ASSERT(                                                                              \
		DT_NODE_HAS_COMPAT(MESON_GPIO_PINCTRL(n), MESON_GPIO_PINCTRL_COMPAT(n)) != 0,      \
		DT_NODE_PATH(DT_DRV_INST(n)) ": pin controller belongs to another GPIO domain");   \
	static const struct meson_gpio_config meson_gpio_config_##n = {                            \
		.common = GPIO_COMMON_CONFIG_FROM_DT_INST(n),                                      \
		.domain = DEVICE_DT_GET(MESON_GPIO_PARENT(n)),                                     \
		.bank = (uint8_t)MESON_GPIO_BANK(n),                                               \
		MESON_GPIO_INTC_INIT(n)};                                                          \
	static struct meson_gpio_data meson_gpio_data_##n;                                         \
	DEVICE_DT_INST_DEFINE(n, meson_gpio_init, NULL, &meson_gpio_data_##n,                      \
			      &meson_gpio_config_##n, PRE_KERNEL_1, CONFIG_GPIO_INIT_PRIORITY,     \
			      &meson_gpio_api);

DT_INST_FOREACH_STATUS_OKAY(MESON_GPIO_DEVICE)
