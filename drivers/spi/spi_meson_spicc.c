/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_g12a_spicc

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(spi_meson_spicc, CONFIG_SPI_LOG_LEVEL);

#include "spi_context.h"
#include "spi_rtio.h"

#define SPICC_RX         0x00U
#define SPICC_TX         0x04U
#define SPICC_CTRL       0x08U
#define SPICC_IRQ_EN     0x0cU
#define SPICC_DMA        0x10U
#define SPICC_STATUS     0x14U
#define SPICC_PERIOD     0x18U
#define SPICC_TEST       0x1cU
#define SPICC_LOAD_CTRL  0x28U
#define SPICC_ENH_CTRL   0x38U
#define SPICC_ENH_DELAY  0x3cU
#define SPICC_ENH_DELAY2 0x40U

#define SPICC_CTRL_ENABLE     ((uint32_t)BIT(0))
#define SPICC_CTRL_CONTROLLER ((uint32_t)BIT(1))
#define SPICC_CTRL_EXCHANGE   ((uint32_t)BIT(2))
#define SPICC_CTRL_CPOL       ((uint32_t)BIT(4))
#define SPICC_CTRL_CPHA       ((uint32_t)BIT(5))
#define SPICC_CTRL_CS         ((uint32_t)GENMASK(13, 12))
#define SPICC_CTRL_WORD_LEN   ((uint32_t)GENMASK(24, 19))
#define SPICC_CTRL_BURST_LEN  ((uint32_t)GENMASK(31, 25))

#define SPICC_IRQ_COMPLETE ((uint32_t)BIT(7))

#define SPICC_STATUS_RX_READY ((uint32_t)(BIT(5) | BIT(3)))
#define SPICC_STATUS_COMPLETE ((uint32_t)BIT(7))

#define SPICC_TEST_FIFO_COUNTS ((uint32_t)GENMASK(9, 0))
#define SPICC_TEST_CONFIG      ((uint32_t)GENMASK(21, 14))
#define SPICC_TEST_DELAY       ((uint32_t)GENMASK(21, 16))
#define SPICC_TEST_FIFO_RESET  ((uint32_t)GENMASK(23, 22))

/* Reset value of the delay configuration field. */
#define SPICC_TEST_DELAY_DEFAULT 0x15U

#define SPICC_ENH_DIV        ((uint32_t)GENMASK(23, 16))
#define SPICC_ENH_DIV_ENABLE ((uint32_t)BIT(24))
#define SPICC_ENH_OUTPUT     ((uint32_t)GENMASK(27, 25))
#define SPICC_ENH_CLK_ON     ((uint32_t)BIT(29))

/* Leave one FIFO entry free to avoid the full-FIFO boundary. */
#define SPICC_BURST_MAX     15U
#define SPICC_HW_CS_COUNT   4U
/* Reserve the last hardware selection when software CS is used. */
#define SPICC_GPIO_CS       (SPICC_HW_CS_COUNT - 1U)
#define SPICC_DIVISOR_MAX   256U
#define SPICC_SOURCE_MAX_HZ 160000000U
/* Higher SCLK rates require timing calibration. */
#define SPICC_SCLK_MAX_HZ   10000000U
#define SPICC_SCLK_INIT_HZ  1000000U
#define SPICC_FIFO_WAIT_US  1000U

struct spicc_config {
	DEVICE_MMIO_ROM;
	const struct device *clock_dev;
	clock_control_subsys_t core;
	clock_control_subsys_t pclk;
	const struct pinctrl_dev_config *pinctrl;
	void (*irq_config)(void);
	uint8_t num_cs;
	uint8_t overrun;
};

struct spicc_data {
	DEVICE_MMIO_RAM;
	struct spi_context ctx;
	struct k_spinlock irq_lock;
	struct k_mutex bus_lock;
	struct k_condvar bus_available;
	bool burst_active;
	const struct spi_config *active_config;
	const struct spi_config *lock_owner;
	const struct spi_config *cs_owner;
	bool cs_active;
	bool cs_assert_value;
	struct gpio_dt_spec held_gpio;
	uint32_t cs_delay;
	uint32_t control;
	uint32_t requested_hz;
	uint32_t actual_hz;
};

static int spicc_acquire(struct spicc_data *data, const struct spi_config *config, bool release)
{
	int ret = k_mutex_lock(&data->bus_lock, K_FOREVER);

	if (ret != 0) {
		return ret;
	}

	if (release) {
		if (data->active_config != NULL) {
			ret = -EBUSY;
		} else if ((data->lock_owner != config) &&
			   ((data->lock_owner != NULL) || (data->cs_owner != config))) {
			ret = -EINVAL;
		} else {
			/* The caller owns a retained bus lock or chip select. */
		}
	} else {
		while ((data->active_config != NULL) ||
		       ((data->lock_owner != NULL) && (data->lock_owner != config))) {
			if ((data->active_config == config) &&
			    ((data->lock_owner == config) ||
			     ((config->operation & SPI_LOCK_ON) != 0U))) {
				ret = -EBUSY;
				break;
			}
			/* Wait for state changes and recheck ownership under the mutex. */
			ret = k_condvar_wait(&data->bus_available, &data->bus_lock, K_FOREVER);
			if (ret != 0) {
				break;
			}
		}
	}
	if (ret == 0) {
		data->active_config = config;
	}
	(void)k_mutex_unlock(&data->bus_lock);
	return ret;
}

static void spicc_finish(struct spicc_data *data, bool update_lock, bool retain_lock)
{
	(void)k_mutex_lock(&data->bus_lock, K_FOREVER);

	if (update_lock) {
		data->lock_owner = retain_lock ? data->active_config : NULL;
	}
	if (!data->cs_active) {
		data->cs_owner = NULL;
	}
	data->active_config = NULL;
	(void)k_condvar_broadcast(&data->bus_available);
	(void)k_mutex_unlock(&data->bus_lock);
}

static int spicc_count_words(const struct spi_buf_set *set, uint8_t dfs, size_t *words)
{
	*words = 0U;
	if (set == NULL) {
		return 0;
	}
	if ((set->count != 0U) && (set->buffers == NULL)) {
		return -EINVAL;
	}

	/* Bound the total byte length as also counted by spi_context. */
	size_t bytes = 0U;

	for (size_t i = 0U; i < set->count; i++) {
		size_t len = set->buffers[i].len;

		if ((len % dfs) != 0U) {
			return -EINVAL;
		}
		if (len > (SIZE_MAX - bytes)) {
			return -EMSGSIZE;
		}
		bytes += len;
	}
	*words = bytes / dfs;

	return 0;
}

static int spicc_control_value(const struct device *dev, const struct spi_config *spi_cfg,
			       uint8_t *dfs, uint32_t *control)
{
	const struct spicc_config *cfg = dev->config;
	uint32_t operation = spi_cfg->operation;
	uint32_t allowed = (uint32_t)(SPI_MODE_CPOL | SPI_MODE_CPHA | SPI_WORD_SIZE_MASK |
				      SPI_LOCK_ON | SPI_HOLD_ON_CS | SPI_CS_ACTIVE_HIGH);
	uint32_t bits = SPI_WORD_SIZE_GET(operation);
	uint32_t cs;

	if (((operation & ~allowed) != 0U) || (spi_cfg->word_delay != 0U)) {
		return -ENOTSUP;
	}
	if (spi_cfg->frequency == 0U) {
		return -EINVAL;
	}
	if (bits == 0U) {
		bits = 8U;
	}
	if ((bits != 8U) && (bits != 16U) && (bits != 32U)) {
		return -ENOTSUP;
	}

	if (spi_cs_is_gpio(spi_cfg)) {
		const struct device *port = spi_cfg->cs.gpio.port;

		if (cfg->num_cs == SPICC_HW_CS_COUNT) {
			return -ENOTSUP;
		}
		if ((port != NULL) && !device_is_ready(port)) {
			LOG_ERR_DEVICE_NOT_READY(port);
			return -ENODEV;
		}
		cs = SPICC_GPIO_CS;
	} else {
		if (spi_cfg->peripheral >= cfg->num_cs) {
			return -EINVAL;
		}
		if (((operation & (SPI_CS_ACTIVE_HIGH | SPI_HOLD_ON_CS)) != 0U) ||
		    (spi_cfg->cs.setup_ns != 0U) || (spi_cfg->cs.hold_ns != 0U)) {
			return -ENOTSUP;
		}
		cs = spi_cfg->peripheral;
	}

	*dfs = (uint8_t)(bits / 8U);
	*control = SPICC_CTRL_ENABLE | SPICC_CTRL_CONTROLLER | FIELD_PREP(SPICC_CTRL_CS, cs) |
		   FIELD_PREP(SPICC_CTRL_WORD_LEN, bits - 1U);
	if ((operation & SPI_MODE_CPOL) != 0U) {
		*control |= SPICC_CTRL_CPOL;
	}
	if ((operation & SPI_MODE_CPHA) != 0U) {
		*control |= SPICC_CTRL_CPHA;
	}

	return 0;
}

static int spicc_program_clock(const struct device *dev, uint32_t frequency)
{
	const struct spicc_config *cfg = dev->config;
	struct spicc_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint64_t target = MIN((uint64_t)frequency * (2ULL * SPICC_DIVISOR_MAX),
			      (uint64_t)SPICC_SOURCE_MAX_HZ);
	uint32_t source_target = (uint32_t)target;
	uint32_t source_hz;
	uint32_t divisor;
	int clk_ret;
	int ret;

	data->requested_hz = 0U;
	sys_write32(0U, base + SPICC_CTRL);
	(void)sys_read32(base + SPICC_CTRL);
	barrier_dsync_fence_full();
	ret = clock_control_off(cfg->clock_dev, cfg->pclk);
	if ((ret != 0) && (ret != -EALREADY)) {
		return ret;
	}
	ret = clock_control_set_rate(cfg->clock_dev, cfg->pclk, UINT_TO_POINTER(source_target));
	if ((ret != 0) && (ret != -EALREADY)) {
		return ret == -ERANGE ? -EINVAL : ret;
	}
	ret = clock_control_on(cfg->clock_dev, cfg->pclk);
	if ((ret != 0) && (ret != -EALREADY)) {
		return ret;
	}
	ret = clock_control_get_rate(cfg->clock_dev, cfg->pclk, &source_hz);
	if (ret != 0) {
		goto clock_off;
	}
	if ((source_hz < 2U) || (source_hz > SPICC_SOURCE_MAX_HZ)) {
		ret = -EINVAL;
		goto clock_off;
	}
	divisor = DIV_ROUND_UP(source_hz, 2U * frequency);
	if ((divisor > SPICC_DIVISOR_MAX) || (source_hz < (2U * divisor))) {
		ret = -EINVAL;
		goto clock_off;
	}

	sys_write32(SPICC_ENH_CLK_ON | SPICC_ENH_OUTPUT | SPICC_ENH_DIV_ENABLE |
			    FIELD_PREP(SPICC_ENH_DIV, divisor - 1U),
		    base + SPICC_ENH_CTRL);
	(void)sys_read32(base + SPICC_ENH_CTRL);
	barrier_dsync_fence_full();
	data->actual_hz = source_hz / (2U * divisor);
	data->requested_hz = frequency;

	return 0;

clock_off:
	clk_ret = clock_control_off(cfg->clock_dev, cfg->pclk);
	if ((clk_ret != 0) && (clk_ret != -EALREADY)) {
		LOG_ERR("Failed to disable serial clock: %d", clk_ret);
	}
	return ret;
}

static int spicc_configure(const struct device *dev, uint32_t frequency, uint32_t control)
{
	struct spicc_data *data = dev->data;
	bool rate_change = data->requested_hz != frequency;

	if (rate_change) {
		uint32_t previous_hz = data->requested_hz;
		int ret = spicc_program_clock(dev, frequency);

		if (ret != 0) {
			if (previous_hz != 0U) {
				int restore = spicc_program_clock(dev, previous_hz);

				if (restore == 0) {
					sys_write32(data->control,
						    DEVICE_MMIO_GET(dev) + SPICC_CTRL);
				} else {
					LOG_ERR("Failed to restore serial clock: %d", restore);
				}
			}
			return ret;
		}
	}
	if (rate_change || (data->control != control)) {
		sys_write32(control, DEVICE_MMIO_GET(dev) + SPICC_CTRL);
		data->control = control;
	}

	return 0;
}

static void spicc_clear_status(mm_reg_t base)
{
	sys_write32(SPICC_STATUS_COMPLETE, base + SPICC_STATUS);
	(void)sys_read32(base + SPICC_STATUS);
	barrier_dsync_fence_full();
}

static int spicc_reset_fifos(mm_reg_t base)
{
	/* Preserve the loopback, swap and delay settings across the FIFO reset. */
	uint32_t test = sys_read32(base + SPICC_TEST) & SPICC_TEST_CONFIG;

	sys_write32(test | SPICC_TEST_FIFO_RESET, base + SPICC_TEST);
	(void)sys_read32(base + SPICC_TEST);
	barrier_dsync_fence_full();
	k_busy_wait(1U);
	sys_write32(test, base + SPICC_TEST);
	spicc_clear_status(base);

	if (!WAIT_FOR((sys_read32(base + SPICC_TEST) & SPICC_TEST_FIFO_COUNTS) == 0U,
		      SPICC_FIFO_WAIT_US, k_busy_wait(1U))) {
		return -ETIMEDOUT;
	}

	return 0;
}

static void spicc_isr(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct spicc_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key = k_spin_lock(&data->irq_lock);

	if (data->burst_active) {
		uint32_t status = sys_read32(base + SPICC_STATUS);

		if ((status & SPICC_STATUS_COMPLETE) != 0U) {
			sys_write32(0U, base + SPICC_IRQ_EN);
			spicc_clear_status(base);
			data->burst_active = false;
			spi_context_complete(&data->ctx, dev, 0);
		}
	} else {
		sys_write32(0U, base + SPICC_IRQ_EN);
		spicc_clear_status(base);
	}

	k_spin_unlock(&data->irq_lock, key);
}

static int spicc_wait_burst(const struct device *dev, k_timeout_t timeout)
{
	struct spicc_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key;
	int ret;

	if (k_sem_take(&ctx->sync, timeout) == 0) {
		return ctx->sync_status;
	}

	/* Resolve the timeout against the ISR before clearing the completion. */
	key = k_spin_lock(&data->irq_lock);
	if (data->burst_active) {
		data->burst_active = false;
		sys_write32(0U, base + SPICC_IRQ_EN);
		sys_write32(0U, base + SPICC_CTRL);
		spicc_clear_status(base);
		ret = -ETIMEDOUT;
	} else {
		ret = ctx->sync_status;
	}
	k_spin_unlock(&data->irq_lock, key);

	return ret;
}

static uint32_t spicc_tx_word(const struct spicc_config *cfg, struct spi_context *ctx, uint8_t dfs)
{
	uint32_t value;

	if (spi_context_tx_buf_on(ctx)) {
		switch (dfs) {
		case 1U:
			value = *ctx->tx_buf;
			break;
		case 2U:
			value = UNALIGNED_GET((const uint16_t *)ctx->tx_buf);
			break;
		default:
			value = UNALIGNED_GET((const uint32_t *)ctx->tx_buf);
			break;
		}
	} else {
		value = (uint32_t)cfg->overrun * 0x01010101U;
	}
	spi_context_update_tx(ctx, dfs, 1U);

	return value;
}

static void spicc_rx_word(struct spi_context *ctx, uint8_t dfs, uint32_t value)
{
	if (spi_context_rx_buf_on(ctx)) {
		switch (dfs) {
		case 1U:
			*ctx->rx_buf = (uint8_t)value;
			break;
		case 2U:
			UNALIGNED_PUT((uint16_t)value, (uint16_t *)ctx->rx_buf);
			break;
		default:
			UNALIGNED_PUT(value, (uint32_t *)ctx->rx_buf);
			break;
		}
	}
	spi_context_update_rx(ctx, dfs, 1U);
}

static int spicc_burst(const struct device *dev, uint8_t dfs, uint32_t words)
{
	const struct spicc_config *cfg = dev->config;
	struct spicc_data *data = dev->data;
	struct spi_context *ctx = &data->ctx;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t control = data->control | FIELD_PREP(SPICC_CTRL_BURST_LEN, words - 1U);
	uint64_t timeout =
		DIV_ROUND_UP((uint64_t)words * (uint64_t)dfs * 8000ULL, (uint64_t)data->actual_hz) +
		(uint64_t)CONFIG_SPI_COMPLETION_TIMEOUT_TOLERANCE;
	uint64_t ticks = k_ms_to_ticks_ceil64(timeout);
	uint64_t bounded_ticks = MIN(ticks, (uint64_t)K_TICK_MAX);
	k_ticks_t timeout_ticks = (k_ticks_t)bounded_ticks;
	k_spinlock_key_t key;
	int ret;

	for (uint32_t i = 0U; i < words; i++) {
		sys_write32(spicc_tx_word(cfg, ctx, dfs), base + SPICC_TX);
	}

	spi_context_clear_completion(ctx);
	key = k_spin_lock(&data->irq_lock);
	spicc_clear_status(base);
	data->burst_active = true;
	sys_write32(SPICC_IRQ_COMPLETE, base + SPICC_IRQ_EN);
	sys_write32(control | SPICC_CTRL_EXCHANGE, base + SPICC_CTRL);
	k_spin_unlock(&data->irq_lock, key);

	ret = spicc_wait_burst(dev, K_TICKS(timeout_ticks));
	if (ret != 0) {
		return ret;
	}

	for (uint32_t i = 0U; i < words; i++) {
		if (!WAIT_FOR((sys_read32(base + SPICC_STATUS) & SPICC_STATUS_RX_READY) != 0U,
			      SPICC_FIFO_WAIT_US, k_busy_wait(1U))) {
			return -ETIMEDOUT;
		}
		spicc_rx_word(ctx, dfs, sys_read32(base + SPICC_RX));
	}
	if (!WAIT_FOR((sys_read32(base + SPICC_TEST) & SPICC_TEST_FIFO_COUNTS) == 0U,
		      SPICC_FIFO_WAIT_US, k_busy_wait(1U))) {
		return -EIO;
	}

	return 0;
}

static void spicc_recover(const struct device *dev)
{
	struct spicc_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	/* No burst is active once the completion or timeout has been resolved. */
	sys_write32(0U, base + SPICC_IRQ_EN);
	sys_write32(0U, base + SPICC_CTRL);
	if (spicc_reset_fifos(base) != 0) {
		LOG_ERR("Failed to reset FIFOs");
		data->requested_hz = 0U;
	} else {
		/* Return native CS and SCLK to their idle levels. */
		sys_write32(data->control, base + SPICC_CTRL);
	}
	spi_context_clear_completion(&data->ctx);
}

static bool spicc_cs_assert_value(const struct spi_config *spi_cfg)
{
	/* Some clients invert CS polarity at runtime without changing the GPIO spec. */
	return ((spi_cfg->operation & SPI_CS_ACTIVE_HIGH) != 0U) ==
	       ((spi_cfg->cs.gpio.dt_flags & GPIO_ACTIVE_LOW) == 0U);
}

static bool spicc_held_cs_matches(const struct spicc_data *data, const struct spi_config *spi_cfg,
				  uint32_t control, uint32_t frequency)
{
	return spi_cs_is_gpio(spi_cfg) && (data->held_gpio.port == spi_cfg->cs.gpio.port) &&
	       (data->held_gpio.pin == spi_cfg->cs.gpio.pin) &&
	       (data->held_gpio.dt_flags == spi_cfg->cs.gpio.dt_flags) &&
	       (data->cs_assert_value == spicc_cs_assert_value(spi_cfg)) &&
	       (data->cs_delay == spi_cfg->cs.delay) && (data->control == control) &&
	       (data->requested_hz == frequency);
}

static int spicc_assert_cs(struct spicc_data *data, const struct spi_config *spi_cfg)
{
	int ret;

	if (data->cs_active || !spi_cs_is_gpio(spi_cfg) || (spi_cfg->cs.gpio.port == NULL)) {
		return 0;
	}
	bool assert_value = spicc_cs_assert_value(spi_cfg);

	/* Also accept GPIO chip selects supplied directly by the caller. */
	if ((data->held_gpio.port != spi_cfg->cs.gpio.port) ||
	    (data->held_gpio.pin != spi_cfg->cs.gpio.pin) ||
	    (data->held_gpio.dt_flags != spi_cfg->cs.gpio.dt_flags)) {
		gpio_flags_t flags = assert_value ? GPIO_OUTPUT_INACTIVE : GPIO_OUTPUT_ACTIVE;

		ret = gpio_pin_configure_dt(&spi_cfg->cs.gpio, flags);
		if (ret != 0) {
			return ret;
		}
		data->held_gpio = spi_cfg->cs.gpio;
	}
	data->cs_delay = spi_cfg->cs.delay;
	data->cs_assert_value = assert_value;
	data->cs_owner = spi_cfg;
	data->cs_active = true;
	ret = gpio_pin_set_dt(&data->held_gpio, data->cs_assert_value ? 1 : 0);
	if (ret == 0) {
		k_busy_wait(data->cs_delay);
	}

	return ret;
}

static int spicc_deassert_cs(struct spicc_data *data)
{
	int ret = 0;

	if (data->cs_active) {
		k_busy_wait(data->cs_delay);
		ret = gpio_pin_set_dt(&data->held_gpio, data->cs_assert_value ? 0 : 1);
		if (ret == 0) {
			data->cs_active = false;
		}
	}

	return ret;
}

static int spicc_transceive(const struct device *dev, const struct spi_config *spi_cfg,
			    const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct spicc_data *data = dev->data;
	size_t tx_words, rx_words, remaining;
	uint32_t frequency;
	uint32_t control;
	uint8_t dfs;
	int ret;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	if (spi_cfg == NULL) {
		return -EINVAL;
	}
	frequency = MIN(spi_cfg->frequency, SPICC_SCLK_MAX_HZ);
	ret = spicc_acquire(data, spi_cfg, false);
	if (ret != 0) {
		return ret;
	}
	ret = spicc_control_value(dev, spi_cfg, &dfs, &control);
	if (ret != 0) {
		goto out;
	}
	ret = spicc_count_words(tx_bufs, dfs, &tx_words);
	if (ret != 0) {
		goto out;
	}
	ret = spicc_count_words(rx_bufs, dfs, &rx_words);
	if (ret != 0) {
		goto out;
	}
	remaining = MAX(tx_words, rx_words);
	if (!spi_cs_is_gpio(spi_cfg) && (remaining > SPICC_BURST_MAX)) {
		ret = -ENOTSUP;
		goto out;
	}
	if (data->cs_active && !spicc_held_cs_matches(data, spi_cfg, control, frequency)) {
		ret = (data->cs_owner == spi_cfg) ? -EINVAL : -EBUSY;
		goto out;
	}
	ret = spicc_configure(dev, frequency, control);
	if (ret != 0) {
		goto out;
	}
	if (data->cs_active) {
		data->cs_owner = spi_cfg;
	}

	data->ctx.config = spi_cfg;
	spi_context_buffers_setup(&data->ctx, tx_bufs, rx_bufs, dfs);
	if (remaining != 0U) {
		ret = spicc_reset_fifos(DEVICE_MMIO_GET(dev));
		if (ret == 0) {
			ret = spicc_assert_cs(data, spi_cfg);
		}
		while ((ret == 0) && (remaining != 0U)) {
			size_t chunk = MIN(remaining, (size_t)SPICC_BURST_MAX);
			uint32_t words = (uint32_t)chunk;

			ret = spicc_burst(dev, dfs, words);
			remaining -= words;
		}
		if (ret != 0) {
			spicc_recover(dev);
		}
	}

	if ((ret != 0) || ((spi_cfg->operation & SPI_HOLD_ON_CS) == 0U)) {
		int cs_ret = spicc_deassert_cs(data);

		if (ret == 0) {
			ret = cs_ret;
		}
	}
out:
	data->ctx.config = NULL;
	spicc_finish(data, ret == 0, (spi_cfg->operation & SPI_LOCK_ON) != 0U);
	return ret;
}

static int spicc_release(const struct device *dev, const struct spi_config *spi_cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct spicc_data *data = dev->data;
	int ret;

	if (k_is_in_isr()) {
		return -EWOULDBLOCK;
	}
	if (spi_cfg == NULL) {
		return -EINVAL;
	}
	ret = spicc_acquire(data, spi_cfg, true);
	if (ret != 0) {
		return ret;
	}
	ret = spicc_deassert_cs(data);
	spicc_finish(data, ret == 0, false);

	return ret;
}

static int spicc_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct spicc_config *cfg = dev->config;
	struct spicc_data *data = dev->data;
	mm_reg_t base;
	int ret;
	int clk_ret;

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->clock_dev);
		return -ENODEV;
	}
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);
	ret = clock_control_on(cfg->clock_dev, cfg->core);
	if ((ret != 0) && (ret != -EALREADY)) {
		return ret;
	}

	sys_write32(0U, base + SPICC_IRQ_EN);
	sys_write32(0U, base + SPICC_CTRL);
	sys_write32(0U, base + SPICC_DMA);
	sys_write32(0U, base + SPICC_PERIOD);
	sys_write32(0U, base + SPICC_LOAD_CTRL);
	sys_write32(0U, base + SPICC_ENH_CTRL);
	sys_write32(0U, base + SPICC_ENH_DELAY);
	sys_write32(0U, base + SPICC_ENH_DELAY2);
	sys_write32(FIELD_PREP(SPICC_TEST_DELAY, SPICC_TEST_DELAY_DEFAULT), base + SPICC_TEST);

	ret = spicc_configure(dev, SPICC_SCLK_INIT_HZ,
			      SPICC_CTRL_ENABLE | SPICC_CTRL_CONTROLLER |
				      FIELD_PREP(SPICC_CTRL_WORD_LEN, 7U));
	if (ret != 0) {
		goto clock_off;
	}
	ret = spicc_reset_fifos(base);
	if (ret != 0) {
		goto clock_off;
	}
	ret = spi_context_cs_configure_all(&data->ctx);
	if (ret != 0) {
		goto clock_off;
	}
	ret = pinctrl_apply_state(cfg->pinctrl, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		goto clock_off;
	}
	cfg->irq_config();

	return 0;

clock_off:
	sys_write32(0U, base + SPICC_CTRL);
	(void)sys_read32(base + SPICC_CTRL);
	barrier_dsync_fence_full();
	clk_ret = clock_control_off(cfg->clock_dev, cfg->pclk);
	if ((clk_ret != 0) && (clk_ret != -EALREADY)) {
		LOG_ERR("Failed to disable serial clock: %d", clk_ret);
	}
	clk_ret = clock_control_off(cfg->clock_dev, cfg->core);
	if ((clk_ret != 0) && (clk_ret != -EALREADY)) {
		LOG_ERR("Failed to disable bus clock: %d", clk_ret);
	}

	return ret;
}

static DEVICE_API(spi, spicc_api) = {
	.transceive = spicc_transceive,
	.release = spicc_release,
#ifdef CONFIG_SPI_RTIO
	.iodev_submit = spi_rtio_iodev_default_submit,
#endif /* CONFIG_SPI_RTIO */
};

#define SPICC_CHECK_GPIO(node)                                                                     \
	BUILD_ASSERT((uint32_t)DT_PROP(DT_PARENT(node), num_cs) < SPICC_HW_CS_COUNT,               \
		     "SPICC GPIO CS requires an unused hardware selection");

#define SPICC_CHECK_NATIVE(node)                                                                   \
	BUILD_ASSERT((uint32_t)DT_REG_ADDR_RAW(node) < (uint32_t)DT_PROP(DT_PARENT(node), num_cs), \
		     "SPICC native CS index out of range");

#define SPICC_CHECK_CHILD(n)                                                                       \
	COND_CODE_1(DT_SPI_DEV_HAS_CS_GPIOS(n), (SPICC_CHECK_GPIO(n)), (SPICC_CHECK_NATIVE(n)))

#define SPICC_DEFAULT_FIRST(n)                                                                     \
	COND_CODE_1(DT_INST_PINCTRL_HAS_NAME(n, default), \
		    (IS_EQ(DT_INST_PINCTRL_NAME_TO_IDX(n, default), 0)), (0))

#ifndef DT_SPI_CTX_HAS_NO_CS_GPIOS
/* Skip null phandles in the GPIO initialization list. */
#define SPICC_GPIO_ELEM(i, n)                                                                      \
	COND_CODE_1(DT_INST_PROP_HAS_IDX(n, cs_gpios, i),                                         \
		    (GPIO_DT_SPEC_INST_GET_BY_IDX(n, cs_gpios, i),), ())

#define SPICC_GPIO_CS_SPECS(n) LISTIFY(DT_INST_PROP_LEN_OR(n, cs_gpios, 0), SPICC_GPIO_ELEM, (), n)

#define SPICC_GPIO_CS_LIST(n)                                                                      \
	static const struct gpio_dt_spec spicc_cs_gpios_##n[] = {{0}, SPICC_GPIO_CS_SPECS(n)};

#define SPICC_GPIO_CS_INIT(n)                                                                      \
	.ctx.cs_gpios = &spicc_cs_gpios_##n[1],                                                    \
	.ctx.num_cs_gpios = ARRAY_SIZE(spicc_cs_gpios_##n) - 1U,
#else
#define SPICC_GPIO_CS_LIST(n)
#define SPICC_GPIO_CS_INIT(n)
#endif /* !DT_SPI_CTX_HAS_NO_CS_GPIOS */

#define SPICC_DATA_DEFINE(n)                                                                       \
	SPICC_GPIO_CS_LIST(n)                                                                      \
	static struct spicc_data spicc_data_##n = {                                                \
		.bus_lock = Z_MUTEX_INITIALIZER(spicc_data_##n.bus_lock),                          \
		.bus_available = Z_CONDVAR_INITIALIZER(spicc_data_##n.bus_available),              \
		SPI_CONTEXT_INIT_SYNC(spicc_data_##n, ctx),                                        \
		SPICC_GPIO_CS_INIT(n)};

#ifdef CONFIG_ARCH_HAS_IRQ_PENDING_OPS
#define SPICC_CLEAR_PENDING(irq) k_irq_clear_pending(irq)
#else
#define SPICC_CLEAR_PENDING(irq) ARG_UNUSED(irq)
#endif /* CONFIG_ARCH_HAS_IRQ_PENDING_OPS */

#define SPICC_IRQ_DEFINE(n)                                                                        \
	static void spicc_irq_config_##n(void)                                                     \
	{                                                                                          \
		irq_disable(DT_INST_IRQN(n));                                                      \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), spicc_isr,                  \
			    DEVICE_DT_INST_GET(n), DT_INST_IRQ_OR(n, flags, 0));                   \
		SPICC_CLEAR_PENDING(DT_INST_IRQN(n));                                              \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}

#define SPICC_DEFINE(n)                                                                            \
	BUILD_ASSERT(SPICC_DEFAULT_FIRST(n), "SPICC requires default as the first pinctrl state"); \
	BUILD_ASSERT((uint32_t)DT_INST_PROP(n, num_cs) <= SPICC_HW_CS_COUNT,                       \
		     "SPICC supports up to four hardware chip selects");                           \
	BUILD_ASSERT((size_t)DT_INST_REG_SIZE(n) >= ((size_t)SPICC_ENH_DELAY2 + sizeof(uint32_t)), \
		     "SPICC register region too small");                                           \
	BUILD_ASSERT(DT_SAME_NODE(DT_INST_CLOCKS_CTLR_BY_NAME(n, core),                            \
				  DT_INST_CLOCKS_CTLR_BY_NAME(n, pclk)) != 0,                      \
		     "SPICC clocks must have the same provider");                                  \
	DT_INST_FOREACH_CHILD_STATUS_OKAY(n, SPICC_CHECK_CHILD)                                    \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	static void spicc_irq_config_##n(void);                                                    \
	static const struct spicc_config spicc_config_##n = {                                      \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(n, core)),                  \
		.core = UINT_TO_POINTER(DT_INST_CLOCKS_CELL_BY_NAME(n, core, id)),                 \
		.pclk = UINT_TO_POINTER(DT_INST_CLOCKS_CELL_BY_NAME(n, pclk, id)),                 \
		.pinctrl = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                      \
		.irq_config = spicc_irq_config_##n,                                                \
		.num_cs = (uint8_t)DT_INST_PROP(n, num_cs),                                        \
		.overrun = (uint8_t)DT_INST_PROP_OR(n, overrun_character, 0),                      \
	};                                                                                         \
	SPICC_DATA_DEFINE(n)                                                                       \
	SPI_DEVICE_DT_INST_DEFINE(n, spicc_init, NULL, &spicc_data_##n, &spicc_config_##n,         \
				  POST_KERNEL, CONFIG_SPI_INIT_PRIORITY, &spicc_api);              \
	SPICC_IRQ_DEFINE(n)

DT_INST_FOREACH_STATUS_OKAY(SPICC_DEFINE)
