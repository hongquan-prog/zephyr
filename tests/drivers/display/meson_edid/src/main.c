/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "meson_hdmi.h"

/* DDC returns validated base and extension blocks to the parser. */
static uint8_t edid[2][128];

int meson_hdmi_read_edid(const struct meson_hdmi_hw *hw, uint8_t block, uint8_t *buf)
{
	ARG_UNUSED(hw);

	if (block >= ARRAY_SIZE(edid)) {
		return -EIO;
	}
	memcpy(buf, edid[block], sizeof(edid[block]));
	return 0;
}

static void check_probe(int status, uint32_t expected, bool has_scdc)
{
	const struct meson_hdmi_hw hw = {0};
	uint32_t modes = UINT32_MAX;
	bool scdc = !has_scdc;

	zassert_equal(meson_hdmi_probe(&hw, &modes, &scdc), status);
	zassert_equal(modes, expected);
	zassert_equal(scdc, has_scdc);
}

ZTEST(meson_edid, test_detailed_timing)
{
	/* 1080p60, 148.5 MHz, 280 horizontal and 45 vertical blanking pixels/lines. */
	static const uint8_t timing[18] = {
		0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58,
		0x2c, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e,
	};

	memset(edid, 0, sizeof(edid));
	memcpy(&edid[0][54], timing, sizeof(timing));
	check_probe(0, BIT(1), false);
	edid[0][54 + 8]++; /* Same total blanking but a different front porch. */
	check_probe(0, 0U, false);
	edid[0][54 + 8]--;
	edid[0][54 + 17] |= BIT(7); /* Interlaced */
	check_probe(0, 0U, false);
}

ZTEST(meson_edid, test_uhd_rgb)
{
	static const uint8_t cta[] = {
		2,    3,    17,   0,    0x44, 0x84, 16,   95,
		97, /* Native 720p, 1080p, 2160p30 and 2160p60 */
		0x67, 0xd8, 0x5d, 0xc4, 1,    120,  0x80, 0, /* HDMI Forum, 600 MHz, SCDC */
		0xe2, 0x0e, 97,                              /* Optional 4:2:0-only block */
	};

	memset(edid, 0, sizeof(edid));
	edid[0][126] = 1U;
	memcpy(edid[1], cta, sizeof(cta));
	check_probe(0, GENMASK(3, 0), true);
	edid[1][15] = 0U;
	check_probe(0, GENMASK(2, 0), false);
	edid[1][15] = BIT(7);
	edid[1][14] = 119U;
	check_probe(0, GENMASK(2, 0), true);
	edid[1][14] = 120U;
	edid[1][2] = sizeof(cta);
	check_probe(0, GENMASK(2, 0), true);

	/* Discard all capabilities on truncated blocks or a failed second read. */
	edid[1][2]--;
	check_probe(-EBADMSG, 0U, false);
	edid[1][2] = sizeof(cta);
	edid[0][126] = 2U;
	check_probe(-EIO, 0U, false);
}

ZTEST(meson_edid, test_legacy_hdmi_vic)
{
	/* A legacy HDMI VSDB advertises HDMI_VIC 1 without a CTA video data block. */
	static const uint8_t cta[] = {
		2, 3, 16, 0, 0x6b, 0x03, 0x0c, 0x00, 0x10, 0x00, 0, 60, 0x20, 0, 0x20, 1,
	};

	memset(edid, 0, sizeof(edid));
	edid[0][126] = 1U;
	memcpy(edid[1], cta, sizeof(cta));
	check_probe(0, 0U, false);
}

ZTEST_SUITE(meson_edid, NULL, NULL, NULL, NULL, NULL);
