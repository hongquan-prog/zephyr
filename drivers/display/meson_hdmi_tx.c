/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include "meson_hdmi.h"

/* A311D section 10.2.3.43: TOP uses words, the DesignWare core uses bytes. */
#define TOP_RESET        0x8000U
#define TOP_CLOCKS       0x8004U
#define TOP_FILTER       0x8008U
#define TOP_IRQ_ENABLE   0x800cU
#define TOP_OUTPUT       0x8018U
#define TOP_PATTERN_LOW  0x8028U
#define TOP_PATTERN_HIGH 0x802cU
#define TOP_PATTERN_CTL  0x8030U
#define TOP_STATUS       0x8038U
#define TOP_DDC_PADS     0x80acU

#define DDC_EVENTS       0x0105U
#define DDC_ERROR        BIT(0)
#define DDC_DONE         BIT(1)
#define DDC_TARGET       0x7e00U
#define DDC_OFFSET       0x7e01U
#define DDC_OUTPUT       0x7e02U
#define DDC_INPUT        0x7e03U
#define DDC_COMMAND      0x7e04U
#define DDC_READ         BIT(0)
#define DDC_SEGMENT_READ BIT(1)
#define DDC_WRITE        BIT(4)
#define DDC_SPEED        0x7e07U
#define DDC_SEGMENT_ADDR 0x7e08U
#define DDC_RESET        0x7e09U
#define DDC_SEGMENT      0x7e0aU
#define DDC_HIGH_MSB     0x7e0bU
#define DDC_LOW_MSB      0x7e0dU

#define EDID_ADDR             0x50U
#define EDID_SIZE             128U
#define EDID_BLOCK_TIMEOUT_MS 150U
#define SCDC_ADDR             0x54U
#define SCDC_SINK_REV         0x01U
#define SCDC_SOURCE_REV       0x02U
#define SCDC_LINK             0x20U
#define SCDC_SCRAMBLE         BIT(0)
#define SCDC_DIV40            BIT(1)

#define SAMPLE_FORMAT    0x0200U
#define SAMPLE_STUFF     0x0201U
#define PACK_DEPTH       0x0801U
#define PACK_STUFF       0x0802U
#define PACK_MODE        0x0804U
#define FRAME_INPUT      0x1000U
#define FRAME_WIDTH      0x1001U
#define FRAME_HBLANK     0x1003U
#define FRAME_HEIGHT     0x1005U
#define FRAME_VBLANK     0x1007U
#define FRAME_HFRONT     0x1008U
#define FRAME_HSYNC      0x100aU
#define FRAME_VFRONT     0x100cU
#define FRAME_VSYNC      0x100dU
#define FRAME_CONTROL    0x1011U
#define FRAME_EXTENDED   0x1012U
#define FRAME_SPACING    0x1013U
#define FRAME_PREAMBLE   0x1014U
#define FRAME_AVI3       0x1017U
#define FRAME_GCP        0x1018U
#define FRAME_AVI0       0x1019U
#define FRAME_AVI1       0x101aU
#define FRAME_AVI2       0x101bU
#define FRAME_VIC        0x101cU
#define FRAME_AUDIO_INFO 0x1025U
#define FRAME_LAYOUT     0x1063U
#define FRAME_VALIDITY   0x1065U
#define FRAME_USER       0x1066U
#define FRAME_IEC        0x1067U
#define FRAME_AUTO       0x10b7U
#define FRAME_REPEAT     0x10e0U
#define FRAME_SCRAMBLE   0x10e1U
#define FRAME_PACKETS    0x10e3U
#define VIDEO_AUTO       (BIT(3) | BIT(2))
#define VIDEO_PACKETS    (BIT(2) | BIT(1))
#define AUDIO_AUTO       (BIT(1) | BIT(0))
#define AUDIO_PACKETS    (BIT(3) | BIT(0))
#define I2S_INPUT        0x3100U
#define I2S_FORMAT       0x3101U
#define I2S_STREAM       0x3103U
#define ACR_N_LOW        0x3200U
#define ACR_N_MID        0x3201U
#define ACR_N_HIGH       0x3202U
#define ACR_CTS_LOW      0x3203U
#define ACR_CTS_HIGH     0x3205U
#define CLOCK_DISABLE    0x4001U
#define CLOCK_VIDEO_ONLY (BIT(6) | BIT(5) | BIT(3) | BIT(2))
#define DOMAIN_RESET     0x4002U
#define VIDEO_PATH       0x4004U
#define CSC_MODE         0x4100U
#define CSC_PRECISION    0x4101U
#define CSC_MATRIX       0x4102U

static void write_pair(mm_reg_t addr, uint16_t value)
{
	sys_write8((uint8_t)value, addr);
	sys_write8((uint8_t)(value >> 8), addr + 1U);
}

bool meson_hdmi_connected(const struct meson_hdmi_hw *hw)
{
	return (sys_read32(hw->tx + TOP_STATUS) & BIT(0)) != 0U;
}

static void ddc_init(mm_reg_t tx)
{
	/* Reset both the DDC master and the Meson bus-idle counter. */
	sys_write8(0U, tx + DDC_RESET);
	k_busy_wait(2U);
	sys_write8(0U, tx + DDC_SPEED);
	/* 24 MHz system clock, 5 us per SCL phase. DDC counts are MSB first. */
	sys_write8(0U, tx + DDC_HIGH_MSB);
	sys_write8(120U, tx + DDC_HIGH_MSB + 1U);
	sys_write8(0U, tx + DDC_LOW_MSB);
	sys_write8(120U, tx + DDC_LOW_MSB + 1U);
	sys_write8(0x30U, tx + DDC_SEGMENT_ADDR);
}

int meson_hdmi_tx_init(const struct meson_hdmi_hw *hw)
{
	mm_reg_t tx = hw->tx;

	sys_write32(0U, tx + TOP_RESET);
	sys_write32(0U, tx + TOP_IRQ_ENABLE);
	sys_write32(0U, tx + TOP_OUTPUT);
	sys_write32(BIT(1) | BIT(0), tx + TOP_CLOCKS);
	sys_write32(BIT(1) | BIT(0), tx + TOP_DDC_PADS);
	/* Qualify HPD for 24 * 1024 cycles before sampling it. */
	sys_write32(24U, tx + TOP_FILTER);
	k_busy_wait(1100U);
	ddc_init(tx);

	return 0;
}

static int ddc_byte(const struct meson_hdmi_hw *hw, uint8_t slave, uint8_t offset, uint8_t command,
		    uint8_t *value)
{
	mm_reg_t tx = hw->tx;
	uint8_t events;

	if (!meson_hdmi_connected(hw)) {
		return -ENODEV;
	}

	sys_write8(DDC_DONE | DDC_ERROR, tx + DDC_EVENTS);
	sys_write8(slave, tx + DDC_TARGET);
	sys_write8(offset, tx + DDC_OFFSET);
	if (command == DDC_WRITE) {
		sys_write8(*value, tx + DDC_OUTPUT);
	}
	sys_write8(command, tx + DDC_COMMAND);

	if (!WAIT_FOR((sys_read8(tx + DDC_EVENTS) & (DDC_DONE | DDC_ERROR)) != 0U, 20000U,
		      k_busy_wait(10U))) {
		ddc_init(tx);
		return -ETIMEDOUT;
	}
	events = sys_read8(tx + DDC_EVENTS);
	sys_write8(DDC_DONE | DDC_ERROR, tx + DDC_EVENTS);
	if ((events & DDC_ERROR) != 0U) {
		ddc_init(tx);
		return -EIO;
	}

	if (command != DDC_WRITE) {
		*value = sys_read8(tx + DDC_INPUT);
	}
	return 0;
}

int meson_hdmi_read_edid(const struct meson_hdmi_hw *hw, uint8_t block, uint8_t *buf)
{
	static const uint8_t header[] = {0U, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0U};
	uint32_t start = k_uptime_get_32();
	uint8_t command = (block < 2U) ? DDC_READ : DDC_SEGMENT_READ;
	uint8_t sum = 0U;

	if (buf == NULL) {
		return -EINVAL;
	}

	sys_write8(block / 2U, hw->tx + DDC_SEGMENT);
	for (uint32_t i = 0U; i < EDID_SIZE; i++) {
		uint8_t offset = (uint8_t)(((block & 1U) * EDID_SIZE) + i);
		int ret = ddc_byte(hw, EDID_ADDR, offset, command, &buf[i]);

		if (ret != 0) {
			return ret;
		}
		if ((k_uptime_get_32() - start) >= EDID_BLOCK_TIMEOUT_MS) {
			return -ETIMEDOUT;
		}
		sum += buf[i];
	}

	if ((sum != 0U) || ((block == 0U) && (memcmp(buf, header, sizeof(header)) != 0))) {
		return -EBADMSG;
	}
	return 0;
}

static int configure_sink(const struct meson_hdmi_hw *hw, bool fast, bool scdc)
{
	uint8_t value;
	int ret;

	if (!scdc) {
		/* Do not probe 0x54 unless the sink advertises SCDC in its EDID. */
		return fast ? -ENOTSUP : 0;
	}

	ret = ddc_byte(hw, SCDC_ADDR, SCDC_SINK_REV, DDC_READ, &value);
	if ((ret != 0) || (value == 0U)) {
		return (ret != 0) ? ret : -ENOTSUP;
	}

	value = 1U;
	ret = ddc_byte(hw, SCDC_ADDR, SCDC_SOURCE_REV, DDC_WRITE, &value);
	if (ret != 0) {
		return ret;
	}

	value = fast ? (SCDC_DIV40 | SCDC_SCRAMBLE) : 0U;
	ret = ddc_byte(hw, SCDC_ADDR, SCDC_LINK, DDC_WRITE, &value);
	if (ret == 0) {
		/* Allow the sink to switch the TMDS clock ratio before driving it. */
		k_busy_wait(1000U);
	}
	return ret;
}

static void configure_rgb(mm_reg_t tx)
{
	/*
	 * BT.709 limited-range Y, Cr, Cb to limited-range G, R, B. Scale 1 uses
	 * Q13 multipliers and half-code offsets so neutral chroma cancels exactly.
	 */
	static const int16_t matrix[] = {
		8192, -3749, -1499, 164,  /* Green */
		8192, 12608, 0,     -394, /* Red */
		8192, 0,     14848, -464, /* Blue */
	};

	sys_write8(0x09U, tx + SAMPLE_FORMAT); /* YCbCr 4:4:4, 8 bits per component */
	sys_write8(0x07U, tx + SAMPLE_STUFF);
	sys_write8(1U, tx + VIDEO_PATH);
	sys_write8(0U, tx + CSC_MODE);
	for (size_t i = 0U; i < ARRAY_SIZE(matrix); i++) {
		uint16_t coeff = (uint16_t)matrix[i] & 0x7fffU;
		mm_reg_t addr = tx + CSC_MATRIX + (2U * i);

		sys_write8((uint8_t)coeff, addr + 1U);
		sys_write8((uint8_t)(coeff >> 8), addr);
	}
	sys_write8(0x41U, tx + CSC_PRECISION);

	/* RGB888 bypasses packing and remapping. Leave the GCP color depth unspecified. */
	sys_write8(0U, tx + PACK_DEPTH);
	sys_write8(0x27U, tx + PACK_STUFF);
	sys_write8(BIT(6) | BIT(2) | BIT(1) | BIT(0), tx + PACK_MODE);
}

static void configure_frame(mm_reg_t tx, const struct meson_hdmi_mode *mode)
{
	write_pair(tx + FRAME_WIDTH, mode->width);
	write_pair(tx + FRAME_HEIGHT, mode->height);
	write_pair(tx + FRAME_HBLANK, mode->hfront + mode->hsync + mode->hback);
	write_pair(tx + FRAME_HFRONT, mode->hfront);
	write_pair(tx + FRAME_HSYNC, mode->hsync);
	sys_write8(mode->vfront + mode->vsync + mode->vback, tx + FRAME_VBLANK);
	sys_write8(mode->vfront, tx + FRAME_VFRONT);
	sys_write8(mode->vsync, tx + FRAME_VSYNC);
	sys_write8(0x10U, tx + FRAME_REPEAT);

	sys_write8(12U, tx + FRAME_CONTROL);
	sys_write8(32U, tx + FRAME_EXTENDED);
	sys_write8(1U, tx + FRAME_SPACING);
	sys_write8(0x0bU, tx + FRAME_PREAMBLE);
	sys_write8(0x16U, tx + FRAME_PREAMBLE + 1U);
	sys_write8(0x21U, tx + FRAME_PREAMBLE + 2U);

	/* AVI InfoFrame: RGB, 16:9, default quantization (limited for these VICs). */
	sys_write8(0U, tx + FRAME_AVI0);
	sys_write8(0x20U, tx + FRAME_AVI1);
	sys_write8(0U, tx + FRAME_AVI2);
	sys_write8(0U, tx + FRAME_AVI3);
	sys_write8(mode->vic, tx + FRAME_VIC);
	sys_write8(BIT(0), tx + FRAME_GCP);
	sys_write8(VIDEO_AUTO, tx + FRAME_AUTO);
	sys_write8(VIDEO_PACKETS, tx + FRAME_PACKETS);
}

int meson_hdmi_tx_start(const struct meson_hdmi_hw *hw, const struct meson_hdmi_mode *mode,
			bool scdc)
{
	mm_reg_t tx = hw->tx;
	bool fast = mode->pixel_clock > 340000000U;
	/* Positive HS, VS and DE, progressive HDMI. Reserve the scrambling keepout area. */
	uint8_t input = 0x78U | (fast ? BIT(7) : 0U);
	int ret;

	sys_write32(0U, tx + TOP_OUTPUT);
	ret = configure_sink(hw, fast, scdc);
	if (ret != 0) {
		return ret;
	}

	/* Four 10-bit symbols form either four clock cycles or a single 1:40 cycle. */
	sys_write32(fast ? 0U : 0x001f001fU, tx + TOP_PATTERN_LOW);
	sys_write32(fast ? 0x03ff03ffU : 0x001f001fU, tx + TOP_PATTERN_HIGH);
	sys_write32(BIT(0), tx + TOP_PATTERN_CTL);
	k_busy_wait(10U);
	sys_write32(BIT(1), tx + TOP_PATTERN_CTL);

	sys_write8(CLOCK_VIDEO_ONLY | BIT(1), tx + CLOCK_DISABLE);
	sys_write8(input, tx + FRAME_INPUT);
	configure_rgb(tx);
	configure_frame(tx, mode);
	sys_write8(fast ? 1U : 0U, tx + FRAME_SCRAMBLE);
	sys_write8(CLOCK_VIDEO_ONLY, tx + CLOCK_DISABLE);
	/* Restart TMDS and reload the frame format to clear any composer overflow. */
	sys_write8(0xfdU, tx + DOMAIN_RESET);
	sys_write8(input, tx + FRAME_INPUT);
	sys_write32(BIT(12), tx + TOP_OUTPUT);
	return 0;
}

void meson_hdmi_tx_stop(const struct meson_hdmi_hw *hw)
{
	sys_write32(0U, hw->tx + TOP_OUTPUT);
	meson_hdmi_audio_stop(hw);
	sys_write8(0U, hw->tx + FRAME_PACKETS);
	sys_write8(0U, hw->tx + FRAME_SCRAMBLE);
	sys_write8(0x7fU, hw->tx + CLOCK_DISABLE);
}

int meson_hdmi_audio_start(const struct meson_hdmi_hw *hw, const struct meson_hdmi_mode *mode,
			   uint32_t rate, uint8_t bits)
{
	mm_reg_t tx = hw->tx;
	uint32_t n;
	uint32_t cts;
	uint8_t frequency;
	uint8_t width;

	switch (rate) {
	case 32000U:
		n = 4096U;
		frequency = 0x03U;
		break;
	case 44100U:
		n = 6272U;
		frequency = 0x00U;
		break;
	case 48000U:
		n = 6144U;
		frequency = 0x02U;
		break;
	default:
		return -ENOTSUP;
	}

	if (bits == 16U) {
		width = 16U;
	} else if ((bits == 24U) || (bits == 32U)) {
		/* A 32-bit I2S slot carries the sample in the most significant 24 bits. */
		width = 24U;
	} else {
		return -ENOTSUP;
	}

	/* The audio bridge provides only BCLK and LRCLK. Use a manual CTS
	 * computed from the TMDS character rate, even with 1:40 clocking.
	 */
	cts = (uint32_t)DIV_ROUND_CLOSEST((uint64_t)mode->pixel_clock * n, 128U * rate);
	if ((cts == 0U) || (cts > 0xfffffU)) {
		return -ERANGE;
	}

	sys_write32(sys_read32(tx + TOP_CLOCKS) | BIT(3), tx + TOP_CLOCKS);
	sys_write8(CLOCK_VIDEO_ONLY & ~BIT(3), tx + CLOCK_DISABLE);
	sys_write8(0xf7U, tx + DOMAIN_RESET);
	sys_write8(BIT(7) | BIT(5), tx + I2S_INPUT);
	sys_write8(width, tx + I2S_FORMAT);
	sys_write8(0U, tx + I2S_STREAM);

	/* Commit both counters atomically with the low byte of N. */
	sys_write8(BIT(7), tx + ACR_N_HIGH);
	sys_write8(BIT(4) | (cts >> 16), tx + ACR_CTS_HIGH);
	write_pair(tx + ACR_CTS_LOW, (uint16_t)cts);
	sys_write8((uint8_t)(n >> 8), tx + ACR_N_MID);
	sys_write8((uint8_t)n, tx + ACR_N_LOW);

	/* Stereo PCM, layout 0. Only the first pair has valid samples. */
	sys_write8(0U, tx + FRAME_LAYOUT);
	sys_write8(0xeeU, tx + FRAME_VALIDITY);
	sys_write8(0U, tx + FRAME_USER);
	sys_write8(2U, tx + FRAME_IEC + 3U);
	sys_write8(1U, tx + FRAME_IEC + 5U);
	sys_write8(frequency, tx + FRAME_IEC + 7U);
	sys_write8(((frequency ^ 0xfU) << 4) | ((width == 16U) ? 2U : 0xbU), tx + FRAME_IEC + 8U);
	sys_write8(0x10U, tx + FRAME_AUDIO_INFO);
	sys_write8(0U, tx + FRAME_AUDIO_INFO + 1U);
	sys_write8(0U, tx + FRAME_AUDIO_INFO + 2U);
	sys_write8(0U, tx + FRAME_AUDIO_INFO + 3U);
	sys_write8(BIT(5) | BIT(0), tx + I2S_INPUT);
	sys_write8(VIDEO_AUTO | AUDIO_AUTO, tx + FRAME_AUTO);
	sys_write8(VIDEO_PACKETS | AUDIO_PACKETS, tx + FRAME_PACKETS);
	return 0;
}

void meson_hdmi_audio_stop(const struct meson_hdmi_hw *hw)
{
	mm_reg_t tx = hw->tx;

	sys_write8(VIDEO_PACKETS, tx + FRAME_PACKETS);
	sys_write8(VIDEO_AUTO, tx + FRAME_AUTO);
	sys_write8(0U, tx + I2S_INPUT);
	sys_write8(CLOCK_VIDEO_ONLY, tx + CLOCK_DISABLE);
	sys_write32(sys_read32(tx + TOP_CLOCKS) & ~BIT(3), tx + TOP_CLOCKS);
}
