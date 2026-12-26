/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_DISPLAY_MESON_HDMI_H_
#define ZEPHYR_DRIVERS_DISPLAY_MESON_HDMI_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/sys/device_mmio.h>

#define MESON_AUDIO_TOHDMITX_CTRL0 0x744U

struct meson_hdmi_hw {
	const struct device *hhi_dev;
	mm_reg_t hhi;
	mm_reg_t ao;
	const struct reset_dt_spec *resets;
	const struct device *clk;
	mm_reg_t vpu;
	mm_reg_t tx;
	mm_reg_t audio;
	uint8_t owned_gates;
};

struct meson_hdmi_mode {
	uint32_t pixel_clock;
	uint16_t width;
	uint16_t height;
	uint16_t hfront;
	uint16_t hsync;
	uint16_t hback;
	uint16_t vfront;
	uint16_t vsync;
	uint16_t vback;
	uint8_t vic;
};

extern const struct meson_hdmi_mode meson_hdmi_modes[4];
int meson_hdmi_probe(const struct meson_hdmi_hw *hw, uint32_t *modes, bool *scdc);
int meson_hdmi_power_on(struct meson_hdmi_hw *hw);
void meson_hdmi_power_off(struct meson_hdmi_hw *hw);
int meson_hdmi_clock_set(const struct meson_hdmi_hw *hw, const struct meson_hdmi_mode *mode);
void meson_hdmi_phy_enable(const struct meson_hdmi_hw *hw);
int meson_hdmi_vpu_start(const struct meson_hdmi_hw *hw, const struct meson_hdmi_mode *mode,
			 uint8_t canvas);
void meson_hdmi_vpu_stop(const struct meson_hdmi_hw *hw);
void meson_hdmi_vpu_blank(const struct meson_hdmi_hw *hw, bool blank);
int meson_hdmi_tx_init(const struct meson_hdmi_hw *hw);
int meson_hdmi_tx_start(const struct meson_hdmi_hw *hw, const struct meson_hdmi_mode *mode,
			bool scdc);
void meson_hdmi_tx_stop(const struct meson_hdmi_hw *hw);
bool meson_hdmi_connected(const struct meson_hdmi_hw *hw);
int meson_hdmi_read_edid(const struct meson_hdmi_hw *hw, uint8_t block, uint8_t *buf);

void meson_hdmi_vpu_route(const struct meson_hdmi_hw *hw);
void meson_hdmi_vpu_audio(const struct meson_hdmi_hw *hw, bool enable);
int meson_hdmi_stream_enable(uint32_t rate, uint8_t bits);
void meson_hdmi_stream_disable(void);
int meson_hdmi_audio_start(const struct meson_hdmi_hw *hw, const struct meson_hdmi_mode *mode,
			   uint32_t rate, uint8_t bits);
void meson_hdmi_audio_stop(const struct meson_hdmi_hw *hw);

#endif /* ZEPHYR_DRIVERS_DISPLAY_MESON_HDMI_H_ */
