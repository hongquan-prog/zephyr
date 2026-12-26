/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "meson_hdmi.h"

#define CTA_EXTENSION         0x02U
#define CTA_VIDEO             2U
#define CTA_VENDOR            3U
#define CTA_EXTENDED          7U
#define CTA_Y420_ONLY         0x0eU
#define CTA_HDMI_FORUM        0x79U
#define HDMI_FORUM_OUI        0xc45dd8U
#define HDMI_SCDC             BIT(7)
#define DTD_SIZE              18U
#define EDID_PROBE_TIMEOUT_MS 500U

const struct meson_hdmi_mode meson_hdmi_modes[4] = {
	/* Pixel clock, dimensions, horizontal and vertical porches and sync, CTA VIC. */
	{74250000U, 1280U, 720U, 110U, 40U, 220U, 5U, 5U, 20U, 4U},
	{148500000U, 1920U, 1080U, 88U, 44U, 148U, 4U, 5U, 36U, 16U},
	{297000000U, 3840U, 2160U, 176U, 88U, 296U, 8U, 10U, 72U, 95U},
	{594000000U, 3840U, 2160U, 176U, 88U, 296U, 8U, 10U, 72U, 97U},
};

struct sink_caps {
	uint32_t video;
	uint32_t y420_only;
	bool scdc;
	bool fast_tmds;
};

static uint32_t vic_mask(uint8_t vic)
{
	for (size_t i = 0U; i < ARRAY_SIZE(meson_hdmi_modes); i++) {
		if (vic == meson_hdmi_modes[i].vic) {
			return BIT(i);
		}
	}
	return 0U;
}

static uint32_t detailed_modes(const uint8_t *block, size_t start, size_t end)
{
	uint32_t modes = 0U;

	for (size_t pos = start; pos + DTD_SIZE <= end; pos += DTD_SIZE) {
		const uint8_t *d = &block[pos];
		uint32_t hz = (uint32_t)sys_get_le16(d) * 10000U;
		uint32_t width = d[2] | ((d[4] & 0xf0U) << 4);
		uint32_t height = d[5] | ((d[7] & 0xf0U) << 4);
		uint32_t hblank = d[3] | ((d[4] & 0xfU) << 8);
		uint32_t vblank = d[6] | ((d[7] & 0xfU) << 8);

		/* ENCP uses progressive scan and separate positive sync pulses. */
		if ((hz == 0U) || ((d[17] & 0x9eU) != 0x1eU) || (d[11] != 0U)) {
			continue;
		}

		for (size_t i = 0U; i < ARRAY_SIZE(meson_hdmi_modes); i++) {
			const struct meson_hdmi_mode *m = &meson_hdmi_modes[i];

			/* Include the 1000/1001 variant rounded to EDID's 10 kHz units. */
			if ((width == m->width) && (height == m->height) &&
			    (hblank == (uint32_t)m->hfront + m->hsync + m->hback) &&
			    (vblank == (uint32_t)m->vfront + m->vsync + m->vback) &&
			    (d[8] == m->hfront) && (d[9] == m->hsync) &&
			    ((d[10] >> 4) == m->vfront) && ((d[10] & 0xfU) == m->vsync) &&
			    (hz <= m->pixel_clock) &&
			    (m->pixel_clock - hz <= (m->pixel_clock / 1000U) + 5000U)) {
				modes |= BIT(i);
			}
		}
	}
	return modes;
}

static int parse_cta(const uint8_t *block, struct sink_caps *caps)
{
	size_t end = block[2];

	if (end == 0U) {
		return 0;
	}
	if ((end < 4U) || (end > 127U)) {
		return -EBADMSG;
	}

	for (size_t pos = 4U; pos < end;) {
		uint8_t tag = block[pos] >> 5;
		size_t len = block[pos] & 0x1fU;
		const uint8_t *payload = &block[pos + 1U];

		pos += len + 1U;
		if (pos > end) {
			return -EBADMSG;
		}
		if (tag == CTA_VIDEO) {
			for (size_t i = 0U; i < len; i++) {
				/* Bit 7 is the native flag only for VICs 1 through 64. */
				uint8_t svd = payload[i];

				caps->video |= vic_mask(svd <= 192U ? (svd & 0x7fU) : svd);
			}
		} else if ((tag == CTA_EXTENDED) && (len > 0U) && (payload[0] == CTA_Y420_ONLY)) {
			for (size_t i = 1U; i < len; i++) {
				caps->y420_only |= vic_mask(payload[i]);
			}
		} else if ((len >= 7U) &&
			   (((tag == CTA_VENDOR) && (sys_get_le24(payload) == HDMI_FORUM_OUI)) ||
			    ((tag == CTA_EXTENDED) && (payload[0] == CTA_HDMI_FORUM)))) {
			/* HF-VSDB and HF-SCDB encode the maximum TMDS rate in 5 MHz units. */
			if ((payload[5] & HDMI_SCDC) != 0U) {
				caps->scdc = true;
				caps->fast_tmds |= payload[4] >= 120U;
			}
		} else {
			/* Other CTA blocks do not describe the supported RGB modes. */
		}
	}

	caps->video |= detailed_modes(block, end, 127U);
	return 0;
}

int meson_hdmi_probe(const struct meson_hdmi_hw *hw, uint32_t *modes, bool *scdc)
{
	struct sink_caps caps = {0};
	uint32_t start = k_uptime_get_32();
	uint8_t block[128];
	uint8_t extensions;
	int ret;

	*modes = 0U;
	*scdc = false;
	ret = meson_hdmi_read_edid(hw, 0U, block);
	if (ret != 0) {
		return ret;
	}

	caps.video = detailed_modes(block, 54U, 126U);
	extensions = block[126];
	for (uint16_t i = 1U; i <= extensions; i++) {
		ret = meson_hdmi_read_edid(hw, (uint8_t)i, block);
		if (ret != 0) {
			return ret;
		}
		/* The extension count comes from the sink. Bound the total startup delay. */
		if ((k_uptime_get_32() - start) >= EDID_PROBE_TIMEOUT_MS) {
			return -ETIMEDOUT;
		}
		if (block[0] == CTA_EXTENSION) {
			ret = parse_cta(block, &caps);
			if (ret != 0) {
				return ret;
			}
		}
	}

	if (!caps.fast_tmds) {
		caps.video &= ~vic_mask(97U);
	}
	*scdc = caps.scdc;
	*modes = caps.video & ~caps.y420_only;
	return 0;
}
