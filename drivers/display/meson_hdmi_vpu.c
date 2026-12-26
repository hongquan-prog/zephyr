/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include "meson_hdmi.h"

/* A311D VCBUS addresses are word indices. */
#define VPU_REG(hw, index) ((hw)->vpu + (index) * 4U)

#define HDR_BYPASS   0x1a0cU
#define OSD_PATH     0x1a0eU
#define OSD_CTRL     0x1a10U
#define OSD_DEST_Y   0x1a13U
#define OSD_FORMAT   0x1a1bU
#define OSD_SOURCE_X 0x1a1cU
#define OSD_SOURCE_Y 0x1a1dU
#define OSD_DEST_X   0x1a1eU
#define OSD_FIFO     0x1a2bU
#define OSD_ALPHA    0x1a2dU
#define OSD_UNPACK   0x1a2fU

#define INTERLACED_ENABLE 0x1b57U
#define DVI_CONFIG        0x1b62U
#define PROGRESSIVE_MODE  0x1b68U
#define ENCP_ENABLE       0x1b80U
#define ENCP_MODE         0x1b8dU
#define ENCP_ADVANCED     0x1b8eU
#define ENCP_PIXEL_MAX    0x1b97U
#define ENCP_LAST_PIXEL   0x1ba3U
#define ENCP_FIRST_PIXEL  0x1ba4U
#define ENCP_FIRST_LINE   0x1ba6U
#define ENCP_HSYNC_START  0x1ba7U
#define ENCP_HSYNC_STOP   0x1ba8U
#define ENCP_VSYNC_START  0x1ba9U
#define ENCP_VSYNC_STOP   0x1baaU
#define ENCP_VSYNC_TOP    0x1babU
#define ENCP_VSYNC_BOTTOM 0x1bacU
#define ENCP_LINE_MAX     0x1baeU
#define ENCP_LAST_LINE    0x1bafU
#define ENCP_FILTER       0x1bb8U
#define DVI_HSYNC_START   0x1c30U
#define DVI_HSYNC_STOP    0x1c31U
#define DVI_VSYNC_TOP     0x1c32U
#define DVI_VSYNC_BOTTOM  0x1c34U
#define DVI_VSYNC_START   0x1c36U
#define DVI_VSYNC_STOP    0x1c38U
#define DVI_DE_LEFT       0x1c3aU
#define DVI_DE_RIGHT      0x1c3bU
#define DVI_DE_TOP        0x1c3cU
#define DVI_DE_BOTTOM     0x1c3dU

#define POST_SIZE     0x1d21U
#define POST_HOLD     0x1d22U
#define POST_FIFO     0x1d27U
#define POST_OUTPUT   0x1da5U
#define OSD_VSCALE    0x1dc2U
#define OSD_HSCALE    0x1dc5U
#define OSD_SCALE     0x1dc8U
#define POST_OSD_SIZE 0x1df1U
#define POST_OSD_X    0x1df5U
#define POST_OSD_Y    0x1df6U
#define POST_VIDEO1   0x1dfbU
#define POST_VIDEO2   0x1dfcU
#define POST_OSD1     0x1dfdU
#define POST_OSD2     0x1dfeU

#define VIU_OUTPUT    0x271aU
#define HDMI_BRIDGE   0x271bU
#define HDMI_FORMAT   0x2743U
#define READ_PORT_A   0x2790U
#define READ_PORT_B   0x2799U
#define READ_PORT_L2  0x279dU
#define WRITE_PORT_L2 0x27a2U

#define OSD_HDR          0x38a0U
#define POST_BACKGROUND  0x3968U
/* G12A/G12B place the OSD blender in the 0x39xx VCBUS bank. */
#define MIX_CTRL         0x39b0U
#define MIX_X            0x39b1U
#define MIX_Y            0x39b2U
#define MIX_SIZE0        0x39bbU
#define MIX_SIZE1        0x39bcU
#define MATRIX_RG        0x3d60U
#define MATRIX_BR        0x3d61U
#define MATRIX_GB        0x3d62U
#define MATRIX_CR_RG     0x3d63U
#define MATRIX_CR_B      0x3d64U
#define MATRIX_CLIP      0x3d68U
#define MATRIX_BIAS_Y_CB 0x3d69U
#define MATRIX_BIAS_CR   0x3d6aU
#define MATRIX_BIAS_RG   0x3d6bU
#define MATRIX_BIAS_B    0x3d6cU
#define MATRIX_ENABLE    0x3d6dU

#define SOURCE_ENCP        2U
#define HDMI_SOURCE        GENMASK(1, 0)
#define HDMI_WRITE_DIV     GENMASK(11, 8)
#define HDMI_CB_Y_CR       (4U << 5)
#define HDMI_POSITIVE_SYNC (BIT(3) | BIT(2))
#define POST_PATH          BIT(20)
#define POST_SOURCE_OSD1   (3U << 8)
#define OSD_BLOCK0         (BIT(21) | BIT(0))
#define OSD_FULL_ALPHA     (256U << 12)
#define OSD_LE_ARGB8888    (BIT(15) | (5U << 8) | (1U << 2))
#define MATRIX_COEF(value) ((uint32_t)(value) & GENMASK(12, 0))

static void vpu_write(const struct meson_hdmi_hw *hw, uint32_t index, uint32_t value)
{
	sys_write32(value, VPU_REG(hw, index));
}

static void osd_color(const struct meson_hdmi_hw *hw)
{
	/*
	 * BT.709 RGB to limited-range YCbCr in signed Q3.10. The output
	 * biases are in 10-bit units. Both chroma rows sum to zero.
	 */
	vpu_write(hw, HDR_BYPASS, GENMASK(3, 0));
	vpu_write(hw, OSD_HDR, 0U);
	vpu_write(hw, MATRIX_ENABLE, 0U);
	vpu_write(hw, MATRIX_BIAS_RG, 0U);
	vpu_write(hw, MATRIX_BIAS_B, 0U);
	vpu_write(hw, MATRIX_RG, (187U << 16) | 629U);
	vpu_write(hw, MATRIX_BR, (63U << 16) | MATRIX_COEF(-103));
	vpu_write(hw, MATRIX_GB, (MATRIX_COEF(-347) << 16) | 450U);
	vpu_write(hw, MATRIX_CR_RG, (450U << 16) | MATRIX_COEF(-409));
	vpu_write(hw, MATRIX_CR_B, MATRIX_COEF(-41));
	vpu_write(hw, MATRIX_BIAS_Y_CB, (64U << 16) | 512U);
	vpu_write(hw, MATRIX_BIAS_CR, 512U);
	vpu_write(hw, MATRIX_CLIP, 0U);
	vpu_write(hw, MATRIX_ENABLE, 1U);
}

static void osd_setup(const struct meson_hdmi_hw *hw, const struct meson_hdmi_mode *mode,
		      uint8_t canvas)
{
	uint32_t xmax = mode->width - 1U;
	uint32_t ymax = mode->height - 1U;
	uint32_t size = ((uint32_t)mode->height << 16) | mode->width;

	/* Split memory requests across the two arbiter ports. */
	vpu_write(hw, READ_PORT_A, BIT(16) | BIT(21));
	vpu_write(hw, READ_PORT_B, BIT(16));
	vpu_write(hw, READ_PORT_L2, BIT(20) | BIT(23));
	vpu_write(hw, WRITE_PORT_L2, BIT(17));

	/* Uncompressed canvas, one opaque block at native resolution. */
	vpu_write(hw, OSD_PATH, sys_read32(VPU_REG(hw, OSD_PATH)) & ~BIT(4));
	vpu_write(hw, OSD_UNPACK, 0U);
	vpu_write(hw, OSD_SCALE, 0U);
	vpu_write(hw, OSD_VSCALE, 0U);
	vpu_write(hw, OSD_HSCALE, 0U);
	vpu_write(hw, OSD_FORMAT, ((uint32_t)canvas << 16) | OSD_LE_ARGB8888);
	vpu_write(hw, OSD_SOURCE_X, xmax << 16);
	vpu_write(hw, OSD_SOURCE_Y, ymax << 16);
	vpu_write(hw, OSD_DEST_X, xmax << 16);
	vpu_write(hw, OSD_DEST_Y, ymax << 16);
	vpu_write(hw, OSD_ALPHA, BIT(14) | (255U << 6));
	/* Urgent DDR, 31 hold lines, 32-beat requests, 256-entry FIFO. */
	vpu_write(hw, OSD_FIFO, BIT(0) | (31U << 5) | BIT(10) | (32U << 12) | BIT(23) | (2U << 24));
	osd_color(hw);

	/* Route input zero directly to output zero and disable all other planes. */
	vpu_write(hw, MIX_X, xmax << 16);
	vpu_write(hw, MIX_Y, ymax << 16);
	vpu_write(hw, MIX_SIZE0, size);
	vpu_write(hw, MIX_SIZE1, size);
	vpu_write(hw, MIX_CTRL, (4U << 29) | GENMASK(27, 24) | BIT(20) | 1U);
	vpu_write(hw, POST_VIDEO1, 0U);
	vpu_write(hw, POST_VIDEO2, 0U);
	vpu_write(hw, POST_OSD2, POST_PATH);
	vpu_write(hw, POST_OSD_X, xmax);
	vpu_write(hw, POST_OSD_Y, ymax);
	vpu_write(hw, POST_OSD_SIZE, size);
	vpu_write(hw, POST_SIZE, size);
	vpu_write(hw, POST_OUTPUT, ((uint32_t)mode->width << 16) | mode->height);
	vpu_write(hw, POST_FIFO, (4095U << 20) | 4096U);
	vpu_write(hw, POST_HOLD, (4U << 8) | 4U);
	vpu_write(hw, POST_BACKGROUND, (16U << 16) | (128U << 8) | 128U);
	vpu_write(hw, OSD_CTRL, OSD_BLOCK0 | OSD_FULL_ALPHA);
}

static void encp_setup(const struct meson_hdmi_hw *hw, const struct meson_hdmi_mode *mode)
{
	/* Only VIC 4 uses two ENCP clocks per HDMI pixel. */
	bool repeat = mode->vic == 4U;
	uint32_t clocks = repeat ? 2U : 1U;
	uint32_t active = clocks * mode->width;
	uint32_t line = active + clocks * (mode->hfront + mode->hsync + mode->hback);
	uint32_t frame = (uint32_t)mode->height + mode->vfront + mode->vsync + mode->vback;
	uint32_t sync = clocks * mode->hsync;
	uint32_t left = repeat ? 648U : 148U;
	uint32_t top = (mode->vic == 16U) ? 41U : (frame - mode->height - 1U);
	uint32_t right = left + active;
	uint32_t bottom = top + mode->height;
	uint32_t bridge = HDMI_POSITIVE_SYNC | HDMI_CB_Y_CR;

	/* The HDMI data-enable window trails the VIU fetch by two clocks.
	 * Vertical sync is counted from the horizontal pulse preceding
	 * the first active line. Account for a pulse crossing the line end.
	 */
	uint32_t pulse = right + 2U + clocks * mode->hfront;
	uint32_t hsync = pulse % line;
	uint32_t vsync = (bottom + mode->vfront - 1U + pulse / line) % frame;

	vpu_write(hw, VIU_OUTPUT, SOURCE_ENCP);
	vpu_write(hw, DVI_CONFIG, repeat ? 0x2029U : 1U);
	vpu_write(hw, PROGRESSIVE_MODE, mode->vic == 16U ? BIT(8) : 0U);
	vpu_write(hw, ENCP_MODE, BIT(14) | BIT(6));
	vpu_write(hw, ENCP_ADVANCED, (mode->height == 2160U ? 8U : 24U) | (clocks - 1U));
	vpu_write(hw, ENCP_FILTER, mode->vic == 16U ? 0x1052U : 0x1000U);
	vpu_write(hw, ENCP_PIXEL_MAX, line - 1U);
	vpu_write(hw, ENCP_LINE_MAX, frame - 1U);
	vpu_write(hw, ENCP_FIRST_PIXEL, left);
	vpu_write(hw, ENCP_LAST_PIXEL, right - 1U);
	vpu_write(hw, ENCP_FIRST_LINE, top);
	vpu_write(hw, ENCP_LAST_LINE, bottom - 1U);
	vpu_write(hw, ENCP_HSYNC_START, repeat ? 256U : sync);
	vpu_write(hw, ENCP_HSYNC_STOP, repeat ? 168U : active + 236U);
	vpu_write(hw, ENCP_VSYNC_START, repeat ? 168U : active + 180U);
	vpu_write(hw, ENCP_VSYNC_STOP, repeat ? 256U : active + 244U);
	vpu_write(hw, ENCP_VSYNC_TOP, mode->height == 2160U ? 51U : 0U);
	vpu_write(hw, ENCP_VSYNC_BOTTOM, mode->height == 2160U ? 53U : mode->vsync);

	/* The ENCP end coordinates are inclusive. The bridge excludes them. */
	vpu_write(hw, DVI_DE_LEFT, left + 2U);
	vpu_write(hw, DVI_DE_RIGHT, right + 2U);
	vpu_write(hw, DVI_DE_TOP, top);
	vpu_write(hw, DVI_DE_BOTTOM, bottom);
	vpu_write(hw, DVI_HSYNC_START, hsync);
	vpu_write(hw, DVI_HSYNC_STOP, (hsync + sync) % line);
	vpu_write(hw, DVI_VSYNC_TOP, vsync);
	vpu_write(hw, DVI_VSYNC_BOTTOM, (vsync + mode->vsync) % frame);
	vpu_write(hw, DVI_VSYNC_START, hsync);
	vpu_write(hw, DVI_VSYNC_STOP, hsync);
	vpu_write(hw, HDMI_FORMAT, 0U);
	vpu_write(hw, ENCP_ENABLE, 1U);
	vpu_write(hw, HDMI_BRIDGE, bridge | FIELD_PREP(HDMI_WRITE_DIV, clocks - 1U) | SOURCE_ENCP);
}

void meson_hdmi_vpu_blank(const struct meson_hdmi_hw *hw, bool blank)
{
	/* Keep the encoder and audio clocks running while showing black. */
	vpu_write(hw, POST_OSD1, POST_PATH | (blank ? 0U : POST_SOURCE_OSD1));
}

void meson_hdmi_vpu_stop(const struct meson_hdmi_hw *hw)
{
	meson_hdmi_vpu_blank(hw, true);
	vpu_write(hw, HDMI_BRIDGE, 0U);
	vpu_write(hw, ENCP_ENABLE, 0U);
	vpu_write(hw, OSD_CTRL, 0U);
}

int meson_hdmi_vpu_start(const struct meson_hdmi_hw *hw, const struct meson_hdmi_mode *mode,
			 uint8_t canvas)
{
	if ((mode->vic != 4U) && (mode->vic != 16U) && (mode->vic != 95U) && (mode->vic != 97U)) {
		return -ENOTSUP;
	}

	meson_hdmi_vpu_stop(hw);
	vpu_write(hw, INTERLACED_ENABLE, 0U);
	osd_setup(hw, mode, canvas);
	encp_setup(hw, mode);
	meson_hdmi_vpu_blank(hw, false);
	return 0;
}

void meson_hdmi_vpu_route(const struct meson_hdmi_hw *hw)
{
	uint32_t detached = sys_read32(VPU_REG(hw, HDMI_BRIDGE)) & ~HDMI_SOURCE;

	/* Re-synchronize the asynchronous FIFO after the PHY clock changes. */
	vpu_write(hw, ENCP_ENABLE, 0U);
	vpu_write(hw, HDMI_BRIDGE, detached);
	vpu_write(hw, HDMI_BRIDGE, detached & ~HDMI_WRITE_DIV);
	vpu_write(hw, ENCP_ENABLE, 1U);
	vpu_write(hw, HDMI_BRIDGE, detached);
	vpu_write(hw, HDMI_BRIDGE, detached | SOURCE_ENCP);
}

void meson_hdmi_vpu_audio(const struct meson_hdmi_hw *hw, bool enable)
{
	/* Select TDMOUT B for data, LRCLK and BCLK. Capture on the opposite edge. */
	uint32_t route = BIT(31) | BIT(12) | BIT(8) | BIT(7) | BIT(4);

	sys_write32(enable ? route : 0U, hw->audio + MESON_AUDIO_TOHDMITX_CTRL0);
}
