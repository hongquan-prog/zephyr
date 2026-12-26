/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_g12a_vpu

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#ifdef CONFIG_DISPLAY_MESON_SHELL
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_string_conv.h>
#endif
#ifdef CONFIG_DISPLAY_MESON_NATIVE
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/syscon.h>
#include "meson_hdmi.h"
#endif
#include <zephyr/logging/log.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include "display_framebuffer.h"

LOG_MODULE_REGISTER(display_meson, CONFIG_DISPLAY_LOG_LEVEL);

/* The VPU register numbers in the hardware manual are word offsets. */
#define OSD1_CTRL       (0x1a10U * 4U)
#define OSD1_BLOCK      (0x1a1bU * 4U)
#define OSD1_X          (0x1a1cU * 4U)
#define OSD1_Y          (0x1a1dU * 4U)
#define HDMI_ROUTE      (0x271bU * 4U)
#define HDMI_SOURCE     GENMASK(1, 0)
#define HDMI_ENCP       2U
#define OSD1_LINEAR     BIT(2)
#define OSD1_ACTIVE     (BIT(21) | BIT(0))
#define BLOCK_AFBC      BIT(30)
#define BLOCK_REVERSE   GENMASK(29, 28)
#define BLOCK_INDEX     GENMASK(23, 16)
#define BLOCK_LE        BIT(15)
#define BLOCK_MODE      GENMASK(11, 8)
#define BLOCK_COLOR     GENMASK(5, 2)
#define BLOCK_INTERLACE BIT(1)
#define BLOCK_FORMAT                                                                               \
	(BLOCK_AFBC | BLOCK_REVERSE | BLOCK_LE | BLOCK_MODE | BLOCK_COLOR | BLOCK_INTERLACE)
#define BLOCK_ARGB8888 (BLOCK_LE | FIELD_PREP(BLOCK_MODE, 5U) | FIELD_PREP(BLOCK_COLOR, 1U))
#define COORD_START    GENMASK(12, 0)
#define COORD_END      GENMASK(28, 16)

#define CANVAS_LOW     0x00U
#define CANVAS_HIGH    0x04U
#define CANVAS_COMMAND 0x08U
#define CANVAS_WRITE   BIT(9)

#define HPD_STABLE_SAMPLES 3U
#define HPD_POLL_MS        50U

struct meson_display_config {
	struct display_fb_common_config common;
	DEVICE_MMIO_NAMED_ROM(vpu);
	uintptr_t canvas;
	uintptr_t fb;
	size_t fb_size;
	uint16_t width;
	uint16_t height;
};

struct meson_display_data {
	struct display_fb_common_data common;
	DEVICE_MMIO_NAMED_RAM(vpu);
	mm_reg_t canvas;
	struct k_mutex lock;
#ifdef CONFIG_DISPLAY_MESON_NATIVE
	struct meson_hdmi_hw hw;
	const struct meson_hdmi_mode *mode;
	bool blank;
	bool powered;
	bool suspended;
	bool streaming;
	bool video;
	bool linked;
	bool sample;
	bool pending;
	uint8_t samples;
	uint8_t retries;
#endif
	uint16_t height;
};

#define DEV_CFG(dev)  ((const struct meson_display_config *)(dev)->config)
#define DEV_DATA(dev) ((struct meson_display_data *)(dev)->data)

static void meson_display_caps(const struct device *dev, struct display_capabilities *caps)
{
	static const pixel_format_t formats[] = {PIXEL_FORMAT_ARGB_8888, 0};
	struct meson_display_data *data = DEV_DATA(dev);

	k_mutex_lock(&data->lock, K_FOREVER);
	*caps = (struct display_capabilities){
		.x_resolution = (uint16_t)data->common.pitch,
		.y_resolution = data->height,
		.supported_pixel_formats = formats,
		.current_pixel_format = PIXEL_FORMAT_ARGB_8888,
		.current_orientation = DISPLAY_ORIENTATION_NORMAL,
	};
	k_mutex_unlock(&data->lock);
}

static void *meson_display_framebuffer(const struct device *dev)
{
	return (void *)DEV_DATA(dev)->common.fb_addr;
}

static int meson_display_format(const struct device *dev, pixel_format_t format)
{
	ARG_UNUSED(dev);
	return (format == PIXEL_FORMAT_ARGB_8888) ? 0 : -ENOTSUP;
}

static int meson_display_orientation(const struct device *dev, enum display_orientation orientation)
{
	ARG_UNUSED(dev);
	return (orientation == DISPLAY_ORIENTATION_NORMAL) ? 0 : -ENOTSUP;
}

/* Check the active mode as the framebuffer may hold a larger image. */
static bool meson_display_fits(const struct device *dev, uint16_t x, uint16_t y,
			       const struct display_buffer_descriptor *desc)
{
	const struct meson_display_data *data = DEV_DATA(dev);

	return (desc != NULL) && ((uint32_t)x + desc->width <= data->common.pitch) &&
	       ((uint32_t)y + desc->height <= data->height);
}

static int meson_display_write(const struct device *dev, uint16_t x, uint16_t y,
			       const struct display_buffer_descriptor *desc, const void *buf)
{
	struct meson_display_data *data = DEV_DATA(dev);
	int ret = -EINVAL;

	k_mutex_lock(&data->lock, K_FOREVER);
	if ((buf != NULL) && meson_display_fits(dev, x, y, desc)) {
		ret = display_fb_write(dev, x, y, desc, buf);
	}
	k_mutex_unlock(&data->lock);
	return ret;
}

static int meson_display_read(const struct device *dev, uint16_t x, uint16_t y,
			      const struct display_buffer_descriptor *desc, void *buf)
{
	struct meson_display_data *data = DEV_DATA(dev);
	int ret = -EINVAL;

	k_mutex_lock(&data->lock, K_FOREVER);
	if ((buf != NULL) && meson_display_fits(dev, x, y, desc)) {
		ret = display_fb_read(dev, x, y, desc, buf);
	}
	k_mutex_unlock(&data->lock);
	return ret;
}

static void canvas_set(const struct device *dev, uint8_t index, uint32_t width, uint32_t height)
{
	const struct meson_display_config *cfg = DEV_CFG(dev);
	mm_reg_t canvas = DEV_DATA(dev)->canvas;
	uint64_t entry;

	/* Address and stride use 8-byte units. */
	entry = ((uint64_t)height << 41U) |
		(((uint64_t)width * DISPLAY_FB_BYTES_PER_PIXEL / 8U) << 29U) |
		((uint64_t)cfg->fb / 8U);
	sys_write32((uint32_t)entry, canvas + CANVAS_LOW);
	sys_write32((uint32_t)(entry >> 32U), canvas + CANVAS_HIGH);
	sys_write32((uint32_t)CANVAS_WRITE | index, canvas + CANVAS_COMMAND);
	(void)sys_read32(canvas + CANVAS_HIGH);
}

#ifdef CONFIG_DISPLAY_MESON_NATIVE
#define VPU_NODE                    DT_INST(0, DT_DRV_COMPAT)
#define TX_NODE                     DT_PHANDLE(VPU_NODE, amlogic_hdmi_tx)
#define RESET_SPEC(node, prop, idx) RESET_DT_SPEC_GET_BY_IDX(node, idx),

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1, "One Meson video pipeline");
BUILD_ASSERT(DT_REG_SIZE(TX_NODE) >= 0x10000U, "Incomplete HDMI register window");
BUILD_ASSERT(IS_ENABLED(CONFIG_RESET_MESON), "Native Meson HDMI requires CONFIG_RESET_MESON");
BUILD_ASSERT(DT_REG_SIZE(VPU_NODE) >= 0x10000U, "Incomplete VPU register window");
BUILD_ASSERT(DT_SAME_NODE(DT_CLOCKS_CTLR_BY_IDX(TX_NODE, 0), DT_CLOCKS_CTLR_BY_IDX(TX_NODE, 1)) !=
		     0,
	     "HDMI bus gates must share a controller");

BUILD_ASSERT(DT_REG_SIZE(DT_PHANDLE(VPU_NODE, amlogic_hhi)) >= 0x3b8U, "Incomplete HHI");
BUILD_ASSERT(DT_REG_SIZE(DT_PHANDLE(VPU_NODE, amlogic_ao)) >= 0xecU, "Incomplete RTI");
BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(TX_NODE) != 0, "Enable the HDMI transmitter");
BUILD_ASSERT(DT_PINCTRL_HAS_NAME(TX_NODE, default) != 0, "HDMI needs default pins");
PINCTRL_DT_DEFINE(TX_NODE);

static int meson_hdmi_map(const struct device *dev)
{
	static const struct reset_dt_spec resets[] = {DT_FOREACH_PROP_ELEM(
		VPU_NODE, resets, RESET_SPEC) DT_FOREACH_PROP_ELEM(TX_NODE, resets, RESET_SPEC)};
	const struct device *hhi = DEVICE_DT_GET(DT_PHANDLE(VPU_NODE, amlogic_hhi));
	const struct device *ao = DEVICE_DT_GET(DT_PHANDLE(VPU_NODE, amlogic_ao));
	struct meson_hdmi_hw *hw = &DEV_DATA(dev)->hw;
	int ret;

	BUILD_ASSERT(ARRAY_SIZE(resets) == 14U, "Missing VPU or HDMI reset lines");
	if (!device_is_ready(hhi)) {
		LOG_ERR_DEVICE_NOT_READY(hhi);
		return -ENODEV;
	}
	if (!device_is_ready(ao)) {
		LOG_ERR_DEVICE_NOT_READY(ao);
		return -ENODEV;
	}
	ret = syscon_get_base(hhi, &hw->hhi);
	if (ret != 0) {
		return ret;
	}
	ret = syscon_get_base(ao, &hw->ao);
	if (ret != 0) {
		return ret;
	}
	hw->hhi_dev = hhi;
	hw->resets = resets;
	hw->clk = DEVICE_DT_GET(DT_CLOCKS_CTLR(TX_NODE));
	hw->vpu = DEVICE_MMIO_NAMED_GET(dev, vpu);
	device_map(&hw->tx, DT_REG_ADDR(TX_NODE), DT_REG_SIZE(TX_NODE), K_MEM_CACHE_NONE);
	return 0;
}

static int power_up(struct meson_display_data *data)
{
	int ret = pinctrl_apply_state(PINCTRL_DT_DEV_CONFIG_GET(TX_NODE), PINCTRL_STATE_DEFAULT);

	if (ret != 0) {
		return ret;
	}
	ret = meson_hdmi_power_on(&data->hw);
	if (ret != 0) {
		return ret;
	}
	ret = meson_hdmi_tx_init(&data->hw);
	if (ret != 0) {
		meson_hdmi_power_off(&data->hw);
		return ret;
	}
	data->powered = true;
	return 0;
}

static void video_stop(struct meson_display_data *data)
{
	meson_hdmi_vpu_stop(&data->hw);
	meson_hdmi_tx_stop(&data->hw);
	data->video = false;
}

static void set_layout(struct meson_display_data *data, const struct meson_hdmi_mode *mode)
{
	data->mode = mode;
	data->common.pitch = mode->width;
	data->height = mode->height;
}

static int video_start(const struct device *dev, const struct meson_hdmi_mode *mode, bool scdc)
{
	struct meson_display_data *data = DEV_DATA(dev);
	struct meson_hdmi_hw *hw = &data->hw;
	int ret;

	ret = meson_hdmi_clock_set(hw, mode);
	if (ret != 0) {
		return ret;
	}
	canvas_set(dev, 0U, mode->width, mode->height);
	ret = meson_hdmi_vpu_start(hw, mode, 0U);
	if (ret != 0) {
		return ret;
	}
	meson_hdmi_vpu_blank(hw, data->blank);
	ret = meson_hdmi_tx_start(hw, mode, scdc);
	if (ret != 0) {
		LOG_WRN("HDMI link negotiation failed (%d)", ret);
		return -EAGAIN;
	}
	meson_hdmi_phy_enable(hw);
	meson_hdmi_vpu_route(hw);
	data->video = true;
	set_layout(data, mode);
	return 0;
}

#ifdef CONFIG_DISPLAY_MESON_AUDIO
#define HDMI_AUDIO_NODE DT_PHANDLE(TX_NODE, amlogic_audio)

BUILD_ASSERT(DT_REG_SIZE(HDMI_AUDIO_NODE) >= MESON_AUDIO_TOHDMITX_CTRL0 + sizeof(uint32_t),
	     "Missing HDMI audio route register");

int meson_hdmi_stream_enable(uint32_t rate, uint8_t bits)
{
	const struct device *dev = DEVICE_DT_GET(VPU_NODE);
	struct meson_display_data *data = DEV_DATA(dev);
	struct meson_hdmi_hw *hw = &data->hw;
	int ret;

	if (!device_is_ready(dev)) {
		LOG_ERR_DEVICE_NOT_READY(dev);
		return -ENODEV;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (!data->video) {
		ret = -EHOSTDOWN;
	} else if (data->pending) {
		ret = -EAGAIN;
	} else if (data->streaming) {
		ret = -EBUSY;
	} else {
		if (hw->audio == 0U) {
			device_map(&hw->audio, DT_REG_ADDR(HDMI_AUDIO_NODE),
				   DT_REG_SIZE(HDMI_AUDIO_NODE), K_MEM_CACHE_NONE);
		}
		meson_hdmi_vpu_audio(hw, true);
		ret = meson_hdmi_audio_start(hw, data->mode, rate, bits);
		if (ret == 0) {
			data->streaming = true;
		} else {
			meson_hdmi_vpu_audio(hw, false);
		}
	}
	k_mutex_unlock(&data->lock);
	return ret;
}

void meson_hdmi_stream_disable(void)
{
	struct meson_display_data *data = DEV_DATA(DEVICE_DT_GET(VPU_NODE));

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->streaming) {
		meson_hdmi_audio_stop(&data->hw);
		meson_hdmi_vpu_audio(&data->hw, false);
		data->streaming = false;
	}
	k_mutex_unlock(&data->lock);
}
#endif /* CONFIG_DISPLAY_MESON_AUDIO */

static void power_down(struct meson_display_data *data)
{
	video_stop(data);
	meson_hdmi_power_off(&data->hw);
	data->powered = false;
}

/* Only an explicit request or initial discovery may change the framebuffer pitch. */
static int choose_mode(const struct device *dev, uint8_t vic, bool exact,
		       const struct meson_hdmi_mode **mode, bool *scdc)
{
	const struct meson_display_config *cfg = DEV_CFG(dev);
	struct meson_hdmi_hw *hw = &DEV_DATA(dev)->hw;
	uint32_t supported = 0U;
	int ret = meson_hdmi_probe(hw, &supported, scdc);

	/* A low HPD sample during DDC can signal a change of sink. */
	if ((ret == -ENODEV) && (DEV_DATA(dev)->linked || meson_hdmi_connected(hw))) {
		return -EAGAIN;
	}
	/* Leaving a scrambled link requires an acknowledged SCDC ratio change. */
	if ((ret != 0) && DEV_DATA(dev)->video && (DEV_DATA(dev)->mode->vic == 97U) &&
	    meson_hdmi_connected(hw)) {
		return ret;
	}
	if (!exact && (ret != 0) && (ret != -ENODEV)) {
		return ret;
	}
	if ((ret != 0) && (ret != -ENODEV)) {
		LOG_WRN("EDID read failed (%d)", ret);
	}

	*mode = NULL;
	for (size_t i = 0U; i < ARRAY_SIZE(meson_hdmi_modes); i++) {
		const struct meson_hdmi_mode *candidate = &meson_hdmi_modes[i];

		if ((size_t)candidate->width * candidate->height * DISPLAY_FB_BYTES_PER_PIXEL >
		    cfg->fb_size) {
			continue;
		}
		if (((supported & BIT(i)) == 0U) && ((ret == 0) || (candidate->vic == 97U))) {
			continue;
		}
		if (vic != 0U) {
			if (!exact && (ret == 0) && ((vic == 97U) || (vic == 95U)) &&
			    (candidate->width == 3840U)) {
				/* Both 4K modes use the same framebuffer and porches. */
				*mode = candidate;
			}
			if (candidate->vic == vic) {
				*mode = candidate;
				return 0;
			}
			continue;
		}
		if ((candidate->width == cfg->width) && (candidate->height == cfg->height)) {
			*mode = candidate;
			return 0;
		}
		if (supported != 0U) {
			*mode = candidate;
		}
	}
	return (*mode == NULL) ? -ENOTSUP : 0;
}

static void notify_incompatible(void)
{
	LOG_WRN("HDMI mode unavailable. Stop rendering before selecting a new timing");
}

static int enable_output(const struct device *dev, uint8_t vic)
{
	struct meson_display_data *data = DEV_DATA(dev);
	const struct meson_hdmi_mode *mode;
	bool scdc = false;
	int ret = power_up(data);

	if (ret != 0) {
		return ret;
	}
	data->linked = meson_hdmi_connected(&data->hw);
	data->sample = data->linked;
	data->samples = HPD_STABLE_SAMPLES;
	data->pending = false;
	data->retries = 0U;
	ret = choose_mode(dev, vic, false, &mode, &scdc);
	if (ret != 0) {
		data->pending = data->linked && (ret != -ENOTSUP);
		/* Keep HPD and DDC powered even if this monitor cannot display the framebuffer. */
		video_stop(data);
		notify_incompatible();
		return 0;
	}
	ret = video_start(dev, mode, scdc);
	if (ret == -EAGAIN) {
		/* The sink may disappear between EDID and SCDC. Preserve the selected pitch. */
		video_stop(data);
		set_layout(data, mode);
		data->pending = true;
		return 0;
	}
	if (ret != 0) {
		power_down(data);
	}
	return ret;
}

static void hotplug_poll(const struct device *dev)
{
	struct meson_display_data *data = DEV_DATA(dev);
	const struct meson_hdmi_mode *mode;
	bool scdc = false;
	int ret;

	if (k_mutex_lock(&data->lock, K_NO_WAIT) != 0) {
		return;
	}
	if (!data->powered || data->suspended) {
		goto out;
	}
	if (meson_hdmi_connected(&data->hw) != data->sample) {
		data->sample = !data->sample;
		data->samples = 0U;
		/* Even a short HPD low pulse can signal an EDID change. */
		if (data->linked) {
			data->pending = true;
		}
	}
	if (data->samples < HPD_STABLE_SAMPLES) {
		data->samples++;
		if (data->samples < HPD_STABLE_SAMPLES) {
			goto out;
		}
		if (data->sample != data->linked) {
			data->linked = data->sample;
			data->pending = true;
			LOG_INF("HDMI %s", data->linked ? "connected" : "disconnected");
		}
		data->retries = 0U;
	}
	if (!data->pending || data->streaming) {
		goto out;
	}
	data->pending = false;
	video_stop(data);
	if (!data->linked) {
		goto out;
	}

	/* A replacement sink needs its own SCDC negotiation, even for the same VIC. */
	ret = choose_mode(dev, data->mode->vic, false, &mode, &scdc);
	if (ret == 0) {
		ret = video_start(dev, mode, scdc);
		if (ret != 0) {
			video_stop(data);
		}
	}
	if (ret == -ENOTSUP) {
		notify_incompatible();
	} else if (ret != 0) {
		/* DDC may not be ready immediately after HPD rises. */
		if (data->retries < 2U) {
			data->retries++;
			data->pending = true;
		} else {
			LOG_ERR("Failed to restore HDMI output (%d)", ret);
		}
	} else {
		LOG_INF("HDMI output restored");
	}

out:
	k_mutex_unlock(&data->lock);
}

/* PLL stabilization and DDC transactions must not block the system workqueue. */
static void hotplug_thread(void *arg1, void *arg2, void *arg3)
{
	const struct device *dev = DEVICE_DT_GET(VPU_NODE);

	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);
	while (true) {
		k_msleep(HPD_POLL_MS);
		hotplug_poll(dev);
	}
}

static void start_hotplug_thread(void)
{
	static K_KERNEL_STACK_DEFINE(stack, 2048);
	static struct k_thread thread;

	(void)k_thread_create(&thread, stack, K_KERNEL_STACK_SIZEOF(stack), hotplug_thread, NULL,
			      NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
}

static int meson_display_native(const struct device *dev)
{
	struct meson_display_data *data = DEV_DATA(dev);
	int ret = meson_hdmi_map(dev);

	if (ret != 0) {
		return ret;
	}
	/* An incompatible first sink must not prevent later hotplug recovery. */
	for (size_t i = 0U; i < ARRAY_SIZE(meson_hdmi_modes); i++) {
		const struct meson_hdmi_mode *mode = &meson_hdmi_modes[i];

		if ((mode->width == DEV_CFG(dev)->width) &&
		    (mode->height == DEV_CFG(dev)->height)) {
			set_layout(data, mode);
			data->blank = true;
			ret = enable_output(dev, 0U);
			if (ret == 0) {
				start_hotplug_thread();
			}
			return ret;
		}
	}
	return -EINVAL;
}

#ifdef CONFIG_PM_DEVICE
static int meson_pm(const struct device *dev, enum pm_device_action action)
{
	struct meson_display_data *data = DEV_DATA(dev);
	int ret = 0;

	if (!k_can_yield() || (k_mutex_lock(&data->lock, K_NO_WAIT) != 0)) {
		return -EBUSY;
	}
	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		if (data->streaming) {
			ret = -EBUSY;
			break;
		}
		if (data->powered) {
			power_down(data);
		}
		data->suspended = true;
		break;
	case PM_DEVICE_ACTION_RESUME:
		ret = enable_output(dev, data->mode->vic);
		data->suspended = (ret != 0);
		break;
	default:
		ret = -ENOTSUP;
		break;
	}
	k_mutex_unlock(&data->lock);
	return ret;
}
#endif /* CONFIG_PM_DEVICE */

static int change_mode(const struct device *dev, uint8_t vic, bool exact)
{
	struct meson_display_data *data = DEV_DATA(dev);
	const struct meson_hdmi_mode *mode;
	bool scdc = false;
	bool restore = data->video && !data->pending;
	int ret = choose_mode(dev, vic, exact, &mode, &scdc);

	if (ret != 0) {
		if (ret == -EAGAIN) {
			data->pending = true;
			data->retries = 0U;
		}
		return ret;
	}
	data->pending = false;
	video_stop(data);
	ret = video_start(dev, mode, scdc);
	if (ret != 0) {
		video_stop(data);
		if (restore && (video_start(dev, data->mode, scdc) != 0)) {
			LOG_ERR("Failed to restore the previous HDMI mode");
			video_stop(data);
		}
		if (!data->video && data->linked) {
			data->pending = true;
			data->retries = 0U;
		}
	}
	return ret;
}

static int meson_get_timing(const struct device *dev, struct display_timing *timing)
{
	struct meson_display_data *data = DEV_DATA(dev);
	const struct meson_hdmi_mode *mode;

	if (timing == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	mode = data->mode;
	if (!data->video) {
		k_mutex_unlock(&data->lock);
		return -ENODATA;
	}

	*timing = (struct display_timing){
		.hactive = mode->width,
		.vactive = mode->height,
		.hsync_len = mode->hsync,
		.hfront_porch = mode->hfront,
		.hback_porch = mode->hback,
		.vsync_len = mode->vsync,
		.vfront_porch = mode->vfront,
		.vback_porch = mode->vback,
		.hsync_active = true,
		.vsync_active = true,
		.de_active = true,
		.pixelclk_active = true,
	};
	k_mutex_unlock(&data->lock);
	return 0;
}

static int meson_set_timing(const struct device *dev, const struct display_timing *timing)
{
	struct meson_display_data *data = DEV_DATA(dev);
	const struct meson_hdmi_mode *mode = NULL;
	int ret;

	if ((timing == NULL) || !timing->hsync_active || !timing->vsync_active ||
	    !timing->de_active || !timing->pixelclk_active) {
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	for (size_t i = 0U; i < ARRAY_SIZE(meson_hdmi_modes); i++) {
		const struct meson_hdmi_mode *m = &meson_hdmi_modes[i];

		if ((timing->hactive != m->width) || (timing->vactive != m->height) ||
		    (timing->hsync_len != m->hsync) || (timing->hfront_porch != m->hfront) ||
		    (timing->hback_porch != m->hback) || (timing->vsync_len != m->vsync) ||
		    (timing->vfront_porch != m->vfront) || (timing->vback_porch != m->vback)) {
			continue;
		}

		/* The API omits pixel frequency. Keep the current 4K rate or prefer VIC 95. */
		if ((mode == NULL) || (m->vic == 95U)) {
			mode = m;
		}
		if (data->video && (m == data->mode)) {
			mode = m;
			break;
		}
	}

	if (mode == NULL) {
		ret = -EINVAL;
	} else if ((size_t)mode->width * mode->height * DISPLAY_FB_BYTES_PER_PIXEL >
		   DEV_CFG(dev)->fb_size) {
		ret = -ENOMEM;
	} else if (!data->powered || data->streaming) {
		ret = -EIO;
	} else {
		ret = change_mode(dev, mode->vic, false);
		if (ret != 0) {
			ret = (ret == -ENOTSUP) ? -EINVAL : -EIO;
		}
	}
	k_mutex_unlock(&data->lock);
	return ret;
}

#ifdef CONFIG_DISPLAY_MESON_SHELL
static int hdmi_command(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev = DEVICE_DT_GET(VPU_NODE);
	struct meson_display_data *data = DEV_DATA(dev);
	int ret = 0;

	if (!device_is_ready(dev)) {
		LOG_ERR_DEVICE_NOT_READY(dev);
		return -ENODEV;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (!data->powered) {
		ret = -EHOSTDOWN;
	} else if ((argc == 2U) && (strcmp(argv[1], "status") == 0)) {
		shell_print(sh, "HPD %u, %ux%u, VIC %u, pixel clock %u Hz, blank %u, video %u",
			    meson_hdmi_connected(&data->hw) ? 1U : 0U, data->mode->width,
			    data->mode->height, data->mode->vic, data->mode->pixel_clock,
			    data->blank ? 1U : 0U, data->video ? 1U : 0U);
	} else if ((argc == 2U) && (strcmp(argv[1], "edid") == 0)) {
		uint32_t supported;
		bool scdc;

		ret = meson_hdmi_probe(&data->hw, &supported, &scdc);
		if (ret == 0) {
			shell_print(sh, "SCDC %u", scdc ? 1U : 0U);
			for (size_t i = 0U; i < ARRAY_SIZE(meson_hdmi_modes); i++) {
				if ((supported & BIT(i)) != 0U) {
					shell_print(sh, "VIC %u", meson_hdmi_modes[i].vic);
				}
			}
		}
	} else if ((argc == 3U) && (strcmp(argv[1], "mode") == 0)) {
		unsigned long vic = shell_strtoul(argv[2], 10, &ret);

		if ((ret == 0) && (vic <= UINT8_MAX)) {
			ret = data->streaming ? -EBUSY : change_mode(dev, (uint8_t)vic, true);
		} else {
			ret = -EINVAL;
		}
	} else {
		ret = -EINVAL;
	}
	k_mutex_unlock(&data->lock);
	if (ret != 0) {
		shell_error(sh, "HDMI request failed (%d)", ret);
	}
	return ret;
}

SHELL_CMD_ARG_REGISTER(hdmi, NULL, "status | edid | mode <0=auto|4|16|95|97>", hdmi_command, 2, 1);
#endif /* CONFIG_DISPLAY_MESON_SHELL */

static int meson_blank(const struct device *dev, bool blank)
{
	struct meson_display_data *data = DEV_DATA(dev);

	k_mutex_lock(&data->lock, K_FOREVER);
	data->blank = blank;
	if (data->video) {
		meson_hdmi_vpu_blank(&data->hw, blank);
	}
	k_mutex_unlock(&data->lock);
	return 0;
}

static int meson_blank_on(const struct device *dev)
{
	return meson_blank(dev, true);
}

static int meson_blank_off(const struct device *dev)
{
	return meson_blank(dev, false);
}
#endif /* CONFIG_DISPLAY_MESON_NATIVE */

static DEVICE_API(display, meson_display_api) = {
#ifdef CONFIG_DISPLAY_MESON_NATIVE
	.set_timing = meson_set_timing,
	.get_timing = meson_get_timing,
	.blanking_on = meson_blank_on,
	.blanking_off = meson_blank_off,
#endif
	.read = meson_display_read,
	.write = meson_display_write,
	.get_capabilities = meson_display_caps,
	.get_framebuffer = meson_display_framebuffer,
	.set_pixel_format = meson_display_format,
	.set_orientation = meson_display_orientation,
};

static int meson_display_init(const struct device *dev)
{
	const struct meson_display_config *cfg = DEV_CFG(dev);
	struct meson_display_data *data = DEV_DATA(dev);

	k_mutex_init(&data->lock);
	DEVICE_MMIO_NAMED_MAP(dev, vpu, K_MEM_CACHE_NONE);
	device_map(&data->canvas, cfg->canvas, CANVAS_COMMAND + sizeof(uint32_t), K_MEM_CACHE_NONE);
	device_map(&data->common.fb_addr, cfg->fb, cfg->fb_size, K_MEM_ARM_NORMAL_NC);
#ifdef CONFIG_DISPLAY_MESON_NATIVE
	memset((void *)data->common.fb_addr, 0, cfg->fb_size);
	barrier_dsync_fence_full();
	return meson_display_native(dev);
#else
	mm_reg_t vpu = DEVICE_MMIO_NAMED_GET(dev, vpu);
	uint32_t block;
	uint32_t x;
	uint32_t y;
	uint32_t width;
	uint32_t height;

	if ((FIELD_GET(HDMI_SOURCE, sys_read32(vpu + HDMI_ROUTE)) != HDMI_ENCP) ||
	    ((sys_read32(vpu + OSD1_CTRL) & (OSD1_ACTIVE | OSD1_LINEAR)) != OSD1_ACTIVE)) {
		LOG_ERR("No active HDMI output on OSD1");
		return -ENODEV;
	}

	block = sys_read32(vpu + OSD1_BLOCK);
	x = sys_read32(vpu + OSD1_X);
	y = sys_read32(vpu + OSD1_Y);
	width = (uint32_t)FIELD_GET(COORD_END, x) + 1U;
	height = (uint32_t)FIELD_GET(COORD_END, y) + 1U;
	if (((block & BLOCK_FORMAT) != BLOCK_ARGB8888) || (((x | y) & COORD_START) != 0U) ||
	    (width > cfg->common.width) || (height > cfg->common.height) ||
	    (width * height * DISPLAY_FB_BYTES_PER_PIXEL > cfg->fb_size) ||
	    !IS_ALIGNED(width * DISPLAY_FB_BYTES_PER_PIXEL, 32U)) {
		LOG_ERR("Unsupported OSD1 layout");
		return -ENOTSUP;
	}

	memset((void *)data->common.fb_addr, 0, width * height * DISPLAY_FB_BYTES_PER_PIXEL);
	barrier_dsync_fence_full();
	data->common.pitch = width;
	data->height = (uint16_t)height;
	canvas_set(dev, (uint8_t)FIELD_GET(BLOCK_INDEX, block), width, height);
	return 0;
#endif /* CONFIG_DISPLAY_MESON_NATIVE */
}

#define FRAMEBUFFER(n) DT_INST_PHANDLE(n, memory_region)
#define CANVAS(n)      DT_INST_PHANDLE(n, amlogic_canvas)

/* LVGL sizes static full-screen draw buffers from the devicetree dimensions. */
#if defined(CONFIG_LV_Z_BUFFER_ALLOC_STATIC) &&                                                    \
	(defined(CONFIG_LV_Z_FULL_REFRESH) || defined(CONFIG_LV_Z_DIRECT_RENDERING))
#define FB_SIZE(n)                                                                                 \
	((size_t)DT_INST_PROP(n, width) * DT_INST_PROP(n, height) * DISPLAY_FB_BYTES_PER_PIXEL)
#else
#define FB_SIZE(n) DT_REG_SIZE(FRAMEBUFFER(n))
#endif

#ifdef CONFIG_DISPLAY_MESON_NATIVE
PM_DEVICE_DT_INST_DEFINE(0, meson_pm);
#define MESON_PM(n) PM_DEVICE_DT_INST_GET(n)
#else
#define MESON_PM(n) NULL
#endif

#define MESON_DISPLAY_DEFINE(n)                                                                    \
	BUILD_ASSERT(DT_INST_REG_SIZE(n) >= HDMI_ROUTE + sizeof(uint32_t), "VPU range too small"); \
	BUILD_ASSERT(DT_REG_SIZE(CANVAS(n)) >= CANVAS_COMMAND + sizeof(uint32_t),                  \
		     "Canvas range too small");                                                    \
	BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(CANVAS(n)) != 0, "Canvas must be enabled");           \
	BUILD_ASSERT(DT_NODE_HAS_PROP(FRAMEBUFFER(n), no_map) != 0, "Reserve the framebuffer");    \
	BUILD_ASSERT(IS_ALIGNED(DT_REG_ADDR(FRAMEBUFFER(n)), 32U), "Unaligned framebuffer");       \
	BUILD_ASSERT((uint64_t)DT_REG_ADDR(FRAMEBUFFER(n)) + DT_REG_SIZE(FRAMEBUFFER(n)) <=        \
			     BIT64(32),                                                            \
		     "Canvas requires 32-bit addresses");                                          \
	BUILD_ASSERT(DT_REG_SIZE(FRAMEBUFFER(n)) >= (size_t)DT_INST_PROP(n, width) *               \
							    DT_INST_PROP(n, height) *              \
							    DISPLAY_FB_BYTES_PER_PIXEL,            \
		     "Framebuffer too small");                                                     \
	static struct meson_display_data data_##n;                                                 \
	static const struct meson_display_config config_##n = {                                    \
		.common = {.width = 3840U, .height = 2160U},                                       \
		.width = DT_INST_PROP(n, width),                                                   \
		.height = DT_INST_PROP(n, height),                                                 \
		DEVICE_MMIO_NAMED_ROM_INIT(vpu, DT_DRV_INST(n)),                                   \
		.canvas = DT_REG_ADDR(CANVAS(n)),                                                  \
		.fb = DT_REG_ADDR(FRAMEBUFFER(n)),                                                 \
		.fb_size = FB_SIZE(n),                                                             \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, meson_display_init, MESON_PM(n), &data_##n, &config_##n,          \
			      POST_KERNEL, CONFIG_DISPLAY_INIT_PRIORITY, &meson_display_api);

DT_INST_FOREACH_STATUS_OKAY(MESON_DISPLAY_DEFINE)
