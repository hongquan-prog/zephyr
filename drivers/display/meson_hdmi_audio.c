/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "meson_hdmi.h"

LOG_MODULE_REGISTER(meson_hdmi_audio, CONFIG_AUDIO_CODEC_LOG_LEVEL);

#define TX_NODE      DT_PHANDLE(DT_INST(0, amlogic_meson_g12a_vpu), amlogic_hdmi_tx)
#define TDM_NODE     DT_PHANDLE(TX_NODE, amlogic_audio)
#define CODEC_CLOCKS (I2S_OPT_BIT_CLK_TARGET | I2S_OPT_FRAME_CLK_TARGET)

struct hdmi_codec_data {
	struct k_mutex lock;
	uint32_t rate;
	uint8_t bits;
	bool playing;
};

static int codec_configure(const struct device *dev, struct audio_codec_cfg *cfg)
{
	struct hdmi_codec_data *data = dev->data;
	const struct i2s_config *i2s;
	int ret = 0;

	if (cfg == NULL) {
		return -EINVAL;
	}

	i2s = &cfg->dai_cfg.i2s;
	if ((cfg->dai_route != AUDIO_ROUTE_PLAYBACK) || (cfg->dai_type != AUDIO_DAI_TYPE_I2S) ||
	    (i2s->format != I2S_FMT_DATA_FORMAT_I2S) || (i2s->options != CODEC_CLOCKS) ||
	    (i2s->channels != 2U) || ((i2s->word_size != 16U) && (i2s->word_size != 32U)) ||
	    ((i2s->frame_clk_freq != 32000U) && (i2s->frame_clk_freq != 44100U) &&
	     (i2s->frame_clk_freq != 48000U))) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->playing) {
		ret = -EBUSY;
	} else {
		data->rate = i2s->frame_clk_freq;
		data->bits = i2s->word_size;
	}
	k_mutex_unlock(&data->lock);
	return ret;
}

static int codec_start(const struct device *dev, audio_dai_dir_t dir)
{
	struct hdmi_codec_data *data = dev->data;
	const struct i2s_config *tx;
	int ret;

	if (dir != AUDIO_DAI_DIR_TX) {
		return -ENOTSUP;
	}

	/* The application owns the I2S buffers, clocks and trigger. Check the
	 * actual format on each start because TDM-B can be reconfigured.
	 */
	k_mutex_lock(&data->lock, K_FOREVER);
	tx = i2s_config_get(DEVICE_DT_GET(TDM_NODE), I2S_DIR_TX);
	if (data->playing) {
		ret = -EBUSY;
	} else if ((data->rate == 0U) || (tx == NULL) || (tx->frame_clk_freq != data->rate) ||
		   (tx->word_size != data->bits) || (tx->channels != 2U) ||
		   (tx->format != I2S_FMT_DATA_FORMAT_I2S)) {
		ret = -EINVAL;
	} else {
		ret = meson_hdmi_stream_enable(data->rate, data->bits);
		data->playing = ret == 0;
	}
	k_mutex_unlock(&data->lock);
	return ret;
}

static int codec_stop(const struct device *dev, audio_dai_dir_t dir)
{
	struct hdmi_codec_data *data = dev->data;

	if (dir != AUDIO_DAI_DIR_TX) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->playing) {
		meson_hdmi_stream_disable();
		data->playing = false;
	}
	k_mutex_unlock(&data->lock);
	return 0;
}

static void start_output(const struct device *dev)
{
	int ret = codec_start(dev, AUDIO_DAI_DIR_TX);

	if (ret != 0) {
		LOG_ERR("Failed to start HDMI playback (%d)", ret);
	}
}

static void stop_output(const struct device *dev)
{
	(void)codec_stop(dev, AUDIO_DAI_DIR_TX);
}

static int set_property(const struct device *dev, audio_property_t property,
			audio_channel_t channel, audio_property_value_t value)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(property);
	ARG_UNUSED(channel);
	ARG_UNUSED(value);

	return -ENOTSUP;
}

static int apply_properties(const struct device *dev)
{
	ARG_UNUSED(dev);

	return -ENOTSUP;
}

static int codec_init(const struct device *dev)
{
	const struct device *tdm = DEVICE_DT_GET(TDM_NODE);
	struct hdmi_codec_data *data = dev->data;

	if (!device_is_ready(tdm)) {
		LOG_ERR_DEVICE_NOT_READY(tdm);
		return -ENODEV;
	}
	return k_mutex_init(&data->lock);
}

static DEVICE_API(audio_codec, codec_api) = {
	.configure = codec_configure,
	.start_output = start_output,
	.stop_output = stop_output,
	.set_property = set_property,
	.apply_properties = apply_properties,
	.start = codec_start,
	.stop = codec_stop,
};

static struct hdmi_codec_data codec_data;

DEVICE_DT_DEFINE(TX_NODE, codec_init, NULL, &codec_data, NULL, POST_KERNEL,
		 CONFIG_AUDIO_CODEC_INIT_PRIORITY, &codec_api);
