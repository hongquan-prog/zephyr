/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Interrupt routing for Meson GPIO ports.
 * @ingroup intc_meson_gpio
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_INTC_MESON_GPIO_H_
#define ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_INTC_MESON_GPIO_H_

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup intc_meson_gpio Meson GPIO interrupt controller
 * @ingroup io_interfaces
 * @since 4.6
 * @version 0.1.0
 * @{
 */

/**
 * @brief Notify a GPIO port of a pad interrupt from ISR context.
 *
 * @param port GPIO port owning the route.
 * @param source Pad interrupt source number (0 to 99).
 */
typedef void (*meson_gpio_intc_callback_t)(const struct device *port, uint32_t source);

/**
 * @brief Configure a GPIO interrupt route.
 *
 * GPIO_INT_MODE_DISABLED releases the route. With
 * @kconfig{CONFIG_GPIO_ENABLE_DISABLE_INTERRUPT}, GPIO_INT_MODE_ENABLE_ONLY
 * and GPIO_INT_MODE_DISABLE_ONLY preserve the route and its trigger.
 * All three modes have no effect on an unconfigured source.
 *
 * @kconfig_dep{CONFIG_INTC_MESON_GPIO}
 *
 * @param dev GPIO interrupt controller.
 * @param source Pad interrupt source number (0 to 99).
 * @param mode Edge, level, disabled, or enable/disable-only mode.
 * @param trig Rising, falling, or both edges for edge mode. High or low for
 *             level mode. Ignored otherwise.
 * @param port GPIO port owning the route.
 * @param callback ISR callback for edge and level modes. Ignored otherwise.
 *
 * @retval 0 Success.
 * @retval -ENODEV Interrupt controller is not ready.
 * @retval -EINVAL
 *     - @p dev or @p port is NULL.
 *     - @p source is out of range.
 *     - @p callback is NULL for edge or level mode.
 * @retval -ENOTSUP Unsupported @p mode or combination of @p mode and @p trig.
 * @retval -EBUSY
 *     - Insufficient interrupt channels. Both-edge detection needs two channels.
 *     - Another port owns @p source.
 */
int meson_gpio_intc_configure(const struct device *dev, uint32_t source, enum gpio_int_mode mode,
			      enum gpio_int_trig trig, const struct device *port,
			      meson_gpio_intc_callback_t callback);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_INTERRUPT_CONTROLLER_INTC_MESON_GPIO_H_ */
