/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/dt-bindings/clock/amlogic-meson-g12b-clk.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include "meson_hdmi.h"

LOG_MODULE_DECLARE(display_meson, CONFIG_DISPLAY_LOG_LEVEL);

/* A311D, table 8-6. The sleep and isolation bits share an AO register. */
#define AO_POWER    0xe8U
#define VPU_SLEEP   BIT(8)
#define VPU_ISOLATE BIT(9)
#define TX_MEMORY   0x100U
#define VPU_MEMORY0 0x104U
#define VPU_MEMORY1 0x108U
#define VPU_MEMORY2 0x134U
#define VPU_RESETS  11U
#define TX_RESETS   3U

/* HHI byte offsets */
#define VIDEO_DIV          0x164U
#define ENCP_SELECT        GENMASK(27, 24)
#define VIDEO_DIV_RESET    BIT(17)
#define VIDEO_DIV_ENABLE   BIT(16)
#define VIDEO_DIV_VALUE    GENMASK(7, 0)
#define VIDEO_CLOCK        0x17cU
#define VIDEO_ENABLE       BIT(19)
#define VIDEO_SELECT       GENMASK(18, 16)
#define VIDEO_RESET        BIT(15)
#define VIDEO_DIV2         BIT(1)
#define VIDEO_DIV1         BIT(0)
#define VIDEO_GATES        0x194U
#define TX_PIXEL_ENABLE    BIT(5)
#define ENCP_ENABLE        BIT(2)
#define SHIFT_DIV          0x1a0U
#define SHIFT_ENABLE       BIT(19)
#define SHIFT_LOAD         BIT(15)
#define SHIFT_DIV5         (BIT(17) | 0x739cU)
#define VPU_CLOCK          0x1bcU
#define TX_CLOCK           0x1ccU
#define TX_PIXEL_SELECT    GENMASK(19, 16)
#define TX_SYS_ENABLE      BIT(8)
#define VAPB_CLOCK         0x1f4U
#define VAPB_ENABLE        BIT(30)
#define MUX1_SELECT        BIT(31)
#define MUX0_ENABLE        BIT(8)
#define MUX0_CONFIG        (GENMASK(11, 8) | GENMASK(6, 0))
#define PLL_CTRL           0x320U
#define PLL_LOCKED         GENMASK(31, 30)
#define PLL_RESET          BIT(29)
#define PLL_ENABLE         BIT(28)
#define PLL_DIVIDERS       GENMASK(21, 16)
#define PLL_FRAC           0x324U
#define PLL_SSC            0x328U
#define PLL_ANALOG         0x32cU
#define PHY_DRIVE          0x3a0U
#define PHY_CONTROL        0x3a4U
#define PHY_LANE_ORDER     0x03900000U
#define PHY_CLOCK_AND_FIFO GENMASK(3, 1)
#define PHY_RESET          BIT(0)
#define PHY_BIAS           0x3acU
#define PHY_TRIM           0x3b4U

static void update_field(mm_reg_t reg, uint32_t mask, uint32_t value)
{
	sys_write32((sys_read32(reg) & ~mask) | value, reg);
}

static void stop_pixel_clock(mm_reg_t hhi)
{
	sys_write32(PHY_LANE_ORDER, hhi + PHY_CONTROL);
	update_field(hhi + VIDEO_GATES, TX_PIXEL_ENABLE | ENCP_ENABLE, 0U);
	update_field(hhi + VIDEO_CLOCK, VIDEO_ENABLE | VIDEO_DIV1 | VIDEO_DIV2, 0U);
	update_field(hhi + SHIFT_DIV, SHIFT_ENABLE, 0U);
	update_field(hhi + PLL_CTRL, PLL_ENABLE, 0U);
}

static int start_pll(mm_reg_t hhi, bool uhd, uint32_t dividers)
{
	/* Analog loop settings for the 2.970 GHz and 5.940 GHz VCO bands. */
	static const uint32_t tuning[][4] = {
		{0x0a691c00U, 0x33771290U, 0x39270000U, 0x50540000U},
		{0xea68dc00U, 0x65771290U, 0x39272000U, 0x55540000U},
	};
	const uint32_t *analog = tuning[uhd ? 1U : 0U];
	/* N = 1. Multiply 24 MHz by 123.75 or 247.5 with a Q17 fraction. */
	uint32_t ctrl = 0x0b3a0400U | (uhd ? 247U : 123U);

	sys_write32(ctrl, hhi + PLL_CTRL);
	ctrl |= PLL_ENABLE;
	sys_write32(ctrl | PLL_RESET, hhi + PLL_CTRL);
	sys_write32(uhd ? 0x10000U : 0x18000U, hhi + PLL_FRAC);
	sys_write32(0U, hhi + PLL_SSC);
	for (size_t i = 0U; i < ARRAY_SIZE(tuning[0]); i++) {
		sys_write32(analog[i], hhi + PLL_ANALOG + i * sizeof(uint32_t));
	}

	for (uint32_t attempt = 0U; attempt < 3U; attempt++) {
		sys_write32(ctrl | PLL_RESET, hhi + PLL_CTRL);
		k_busy_wait(10U);
		sys_write32(ctrl, hhi + PLL_CTRL);
		if (WAIT_FOR((sys_read32(hhi + PLL_CTRL) & PLL_LOCKED) == PLL_LOCKED, 1000U,
			     k_busy_wait(10U))) {
			sys_write32((ctrl & ~PLL_DIVIDERS) | dividers, hhi + PLL_CTRL);
			return 0;
		}
	}

	sys_write32(PLL_RESET, hhi + PLL_CTRL);
	return -ETIMEDOUT;
}

static void prepare_phy(const struct meson_hdmi_hw *hw, const struct meson_hdmi_mode *mode)
{
	mm_reg_t hhi = hw->hhi;
	uint32_t drive = 0x33eb4242U;
	uint32_t trim = 0x03U;

	/* TMDS output swing and pre-emphasis depend on the serial lane rate. */
	if (mode->pixel_clock == 297000000U) {
		drive = 0x33eb6262U;
	}
	if (mode->pixel_clock == 594000000U) {
		drive = 0x37eb65c4U;
		trim = 0x080bU;
	}

	sys_write32(drive, hhi + PHY_DRIVE);
	sys_write32(0x2ab0ff3bU, hhi + PHY_BIAS);
	sys_write32(trim, hhi + PHY_TRIM);
	sys_write32(PHY_LANE_ORDER, hhi + PHY_CONTROL);
	k_msleep(100);
}

int meson_hdmi_clock_set(const struct meson_hdmi_hw *hw, const struct meson_hdmi_mode *mode)
{
	mm_reg_t hhi = hw->hhi;
	uint32_t pixel = mode->pixel_clock;
	uint32_t dividers;
	int ret;

	/* The PHY taps the first two power-of-two dividers. The third feeds VCLK. */
	switch (pixel) {
	case 74250000U:
		dividers = 2U << 16; /* /4, /1, /1 */
		break;
	case 148500000U:
		dividers = BIT(18) | BIT(20); /* /1, /2, /2 */
		break;
	case 297000000U:
		dividers = BIT(16); /* /2, /1, /1 */
		break;
	case 594000000U:
		dividers = BIT(20); /* /1, /1, /2 */
		break;
	default:
		return -ENOTSUP;
	}

	stop_pixel_clock(hhi);
	ret = start_pll(hhi, pixel >= 297000000U, dividers);
	if (ret != 0) {
		return ret;
	}

	/* Latch the divide-by-five shift pattern before enabling its output. */
	sys_write32(BIT(17), hhi + SHIFT_DIV);
	sys_write32(BIT(17) | SHIFT_LOAD, hhi + SHIFT_DIV);
	sys_write32(SHIFT_DIV5 | SHIFT_LOAD, hhi + SHIFT_DIV);
	sys_write32(SHIFT_DIV5, hhi + SHIFT_DIV);
	sys_write32(SHIFT_DIV5 | SHIFT_ENABLE, hhi + SHIFT_DIV);

	/* At 720p ENCP consumes two clocks per pixel. At 2160p30 divide VCLK by two. */
	update_field(hhi + VIDEO_DIV,
		     ENCP_SELECT | VIDEO_DIV_RESET | VIDEO_DIV_VALUE | VIDEO_DIV_ENABLE,
		     VIDEO_DIV_ENABLE | (pixel == 297000000U ? 1U : 0U));
	update_field(hhi + TX_CLOCK, TX_PIXEL_SELECT, pixel == 74250000U ? BIT(16) : 0U);
	update_field(hhi + VIDEO_CLOCK,
		     VIDEO_SELECT | VIDEO_RESET | VIDEO_DIV2 | VIDEO_DIV1 | VIDEO_ENABLE,
		     VIDEO_ENABLE | VIDEO_DIV1 | (pixel == 74250000U ? VIDEO_DIV2 : 0U));
	update_field(hhi + VIDEO_GATES, ENCP_ENABLE | TX_PIXEL_ENABLE,
		     ENCP_ENABLE | TX_PIXEL_ENABLE);
	prepare_phy(hw, mode);
	return 0;
}

void meson_hdmi_phy_enable(const struct meson_hdmi_hw *hw)
{
	mm_reg_t hhi = hw->hhi;

	/* After an SCDC ratio change, resume TMDS within 1 to 100 ms. */
	k_busy_wait(2000U);
	for (uint32_t i = 0U; i < 3U; i++) {
		sys_write32(PHY_LANE_ORDER | PHY_CLOCK_AND_FIFO | PHY_RESET, hhi + PHY_CONTROL);
		k_busy_wait(2000U);
		sys_write32(PHY_LANE_ORDER | PHY_CLOCK_AND_FIFO, hhi + PHY_CONTROL);
		k_busy_wait(2000U);
	}
}

static const clock_control_subsys_t bus_gates[] = {
	(clock_control_subsys_t)MESON_G12B_CLK_HTX_PCLK,
	(clock_control_subsys_t)MESON_G12B_CLK_VPU_INTR,
};

static void release_gates(struct meson_hdmi_hw *hw)
{
	for (size_t i = 0U; i < ARRAY_SIZE(bus_gates); i++) {
		uint8_t bit = (uint8_t)BIT(i);

		if ((hw->owned_gates & bit) == 0U) {
			continue;
		}
		if (clock_control_off(hw->clk, bus_gates[i]) != 0) {
			LOG_ERR("Failed to disable HDMI gate %zu", i);
		} else {
			hw->owned_gates &= (uint8_t)~bit;
		}
	}
}

static int enable_gates(struct meson_hdmi_hw *hw)
{
	for (size_t i = 0U; i < ARRAY_SIZE(bus_gates); i++) {
		enum clock_control_status status = clock_control_get_status(hw->clk, bus_gates[i]);
		int ret;

		if (status == CLOCK_CONTROL_STATUS_ON) {
			continue;
		}
		if (status != CLOCK_CONTROL_STATUS_OFF) {
			return -EIO;
		}
		ret = clock_control_on(hw->clk, bus_gates[i]);
		if (ret != 0) {
			return ret;
		}
		hw->owned_gates |= (uint8_t)BIT(i);
	}

	return 0;
}

static int domain_memory(const struct meson_hdmi_hw *hw, bool on)
{
	static const uint16_t banks[] = {VPU_MEMORY0, VPU_MEMORY1, VPU_MEMORY2};

	/* Stagger the SRAM banks to limit inrush current. */
	for (size_t i = 0U; i < ARRAY_SIZE(banks); i++) {
		for (uint32_t shift = 0U; shift < 32U; shift += 2U) {
			uint32_t mask = 3U << shift;

			update_field(hw->hhi + banks[i], mask, on ? 0U : mask);
			k_busy_wait(5U);
		}
	}
	/* The audio controller shares this power register. */
	for (uint32_t bit = 8U; bit < 16U; bit++) {
		uint32_t mask = BIT(bit);
		int ret = syscon_update_bits(hw->hhi_dev, TX_MEMORY, mask, on ? 0U : mask);

		if (ret != 0) {
			return ret;
		}
		k_busy_wait(5U);
	}
	k_busy_wait(20U);
	return 0;
}

static int reset_video_domain(const struct meson_hdmi_hw *hw)
{
	size_t held = 0U;
	int ret = 0;

	for (; held < VPU_RESETS; held++) {
		ret = reset_line_assert_dt(&hw->resets[held]);
		if (ret != 0) {
			break;
		}
	}
	if (ret == 0) {
		update_field(hw->ao + AO_POWER, VPU_ISOLATE, 0U);
		(void)sys_read32(hw->ao + AO_POWER);
	}

	/* Release all lines already asserted, including on partial failure. */
	while (held > 0U) {
		int err = reset_line_deassert_dt(&hw->resets[--held]);

		if (ret == 0) {
			ret = err;
		}
	}
	return ret;
}

void meson_hdmi_power_off(struct meson_hdmi_hw *hw)
{
	mm_reg_t hhi = hw->hhi;

	stop_pixel_clock(hhi);
	sys_write32(0U, hhi + PHY_DRIVE);
	update_field(hhi + TX_CLOCK, TX_SYS_ENABLE, 0U);
	update_field(hw->ao + AO_POWER, VPU_ISOLATE, VPU_ISOLATE);
	k_busy_wait(20U);
	if (domain_memory(hw, false) != 0) {
		LOG_ERR("Failed to power down HDMI memory");
	}
	update_field(hw->ao + AO_POWER, VPU_SLEEP, VPU_SLEEP);
	k_msleep(20);
	update_field(hhi + VAPB_CLOCK, VAPB_ENABLE | MUX0_ENABLE, 0U);
	update_field(hhi + VPU_CLOCK, MUX0_ENABLE, 0U);
	release_gates(hw);
}

int meson_hdmi_power_on(struct meson_hdmi_hw *hw)
{
	mm_reg_t hhi = hw->hhi;
	int ret;

	if (!device_is_ready(hw->clk)) {
		LOG_ERR_DEVICE_NOT_READY(hw->clk);
		return -ENODEV;
	}
	for (size_t i = 0U; i < VPU_RESETS + TX_RESETS; i++) {
		if (!device_is_ready(hw->resets[i].dev)) {
			LOG_ERR_DEVICE_NOT_READY(hw->resets[i].dev);
			return -ENODEV;
		}
	}

	/* Firmware supplies the fixed PLL. Its output gates are read-only here. */
	if ((clock_control_get_status(hw->clk, (clock_control_subsys_t)MESON_G12B_CLK_FCLK_DIV3) !=
	     CLOCK_CONTROL_STATUS_ON) ||
	    (clock_control_get_status(hw->clk, (clock_control_subsys_t)MESON_G12B_CLK_FCLK_DIV4) !=
	     CLOCK_CONTROL_STATUS_ON)) {
		return -EIO;
	}

	ret = enable_gates(hw);
	if (ret != 0) {
		release_gates(hw);
		return ret;
	}

	update_field(hw->ao + AO_POWER, VPU_SLEEP, 0U);
	k_busy_wait(20U);
	ret = domain_memory(hw, true);
	if (ret != 0) {
		goto fail;
	}
	ret = reset_video_domain(hw);
	if (ret != 0) {
		goto fail;
	}

	/* From the fixed 2 GHz PLL, VPU takes /3 and VAPB takes /4 then /2. */
	update_field(hhi + VPU_CLOCK, MUX1_SELECT | MUX0_CONFIG, MUX0_ENABLE);
	update_field(hhi + VAPB_CLOCK, MUX1_SELECT | MUX0_CONFIG | VAPB_ENABLE,
		     VAPB_ENABLE | MUX0_ENABLE | 1U);
	update_field(hhi + TX_CLOCK, GENMASK(15, 0), TX_SYS_ENABLE);

	for (size_t i = VPU_RESETS; i < VPU_RESETS + TX_RESETS; i++) {
		ret = reset_line_toggle_dt(&hw->resets[i]);
		if (ret != 0) {
			goto fail;
		}
	}

	/* Keep the bandgap on during HPD detection and EDID reads. */
	sys_write32(PHY_LANE_ORDER, hhi + PHY_CONTROL);
	sys_write32(0x000b4242U, hhi + PHY_DRIVE);
	return 0;

fail:
	meson_hdmi_power_off(hw);
	return ret;
}
