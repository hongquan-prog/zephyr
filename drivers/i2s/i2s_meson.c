/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_g12b_tdm_b

#include <string.h>

#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/dt-bindings/clock/amlogic-meson-g12b-clk.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>

LOG_MODULE_REGISTER(i2s_meson, CONFIG_I2S_LOG_LEVEL);

/* A311D datasheet, sections 8 (HHI) and 11.9 (audio registers). */
#define HHI_MEM_PD0      0x100U
#define AUDIO_MEMORY     GENMASK(5, 4)
#define AUDIO_GATE       0x000U
#define AUDIO_MCLK_B     0x008U
#define AUDIO_PAD_MCLK   0x01cU
#define AUDIO_PAD_SERIAL 0x020U
#define AUDIO_RESET      0x024U
#define AUDIO_BCLK_B     0x048U
#define AUDIO_PHASE_B    0x04cU
#define AUDIO_RX_CLK     0x084U
#define AUDIO_TX_CLK     0x094U
#define AUDIO_TODDR      0x100U
#define AUDIO_FRDDR      0x1c0U
#define AUDIO_ARB        0x280U
#define AUDIO_RX         0x340U
#define AUDIO_TX         0x540U

#define GATES_B        (BIT(0) | BIT(3) | BIT(7) | BIT(9) | BIT(12))
#define RESET_RX       (BIT(2) | BIT(6))
#define RESET_TX       (BIT(13) | BIT(9))
#define ENABLE         BIT(31)
#define CLOCKS_ON      (BIT(31) | BIT(30))
#define CLOCK_SOURCE_B (BIT(24) | BIT(20))
#define BCLK_INVERT    BIT(29)
#define PHASE_BCLK     (BIT(0) | BIT(2) | BIT(4))
#define PHASE_FRAME    (BIT(1) | BIT(3) | BIT(5))
#define PLL_DIV        16U
#define MCLK_RATIO     256U

#define DMA_CONTROL  0x00U
#define DMA_FIFO     0x04U
#define DMA_START    0x08U
#define DMA_END      0x0cU
#define DMA_PERIOD   0x10U
#define DMA_STATUS   0x14U
#define DMA_CURSOR   0x18U
#define DMA_INITIAL  0x24U
#define DMA_BURST    8U
#define TX_DEPTH     8U
#define TX_MIN_SIZE  (2U * TX_DEPTH * DMA_BURST)
#define DMA_COUNT    BIT(2)
#define DMA_ERRORS   (BIT(4) | BIT(5))
#define DMA_IRQS     (DMA_COUNT | DMA_ERRORS)
#define DMA_IRQ_MASK GENMASK(7, 0)
#define RX_REWIND    BIT(25)
#define TX_REWIND    BIT(12)
#define RX_SYNC      BIT(27)
#define TX_ROUTE_B   (BIT(3) | 1U)
#define RX_SOURCE_B  1U
#define RX_TDMOUT_B  4U
#define FIFO_OUT     BIT(29)
#define FIFO_IN      BIT(28)
#define SWAP_LINEAR  0x76543210U

#define TX_STATUS  0x1cU
#define TX_AFIFO   7U
#define TX_PIPE    5U
#define QUEUE_SIZE 4U

struct audio_block {
	void *data;
	size_t size;
};

struct stream {
	struct i2s_config cfg;
	enum i2s_state state;
	struct k_event event;
	uint32_t generation;
	uint32_t waiters;
	struct audio_block queue[QUEUE_SIZE];
	size_t head;
	size_t count;
	uint8_t *ring;
	uint8_t period;
	bool drain;
	bool returned;
	size_t offset;
	size_t valid[2];
	size_t pending;
	size_t stop_at;
	size_t period_bytes;
	uint8_t tail_irqs;
};

struct meson_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
	struct stream streams[2];
};

struct meson_config {
	DEVICE_MMIO_ROM;
};

#define AUDIO_NODE DT_DRV_INST(0)
#define CLKC       DT_CLOCKS_CTLR_BY_NAME(AUDIO_NODE, pclk)
#define PCLK       ((clock_control_subsys_t)MESON_G12B_CLK_AUDIO)
#define MPLL       ((clock_control_subsys_t)MESON_G12B_CLK_MPLL0)

BUILD_ASSERT(IS_ENABLED(CONFIG_RESET_MESON), "Meson audio requires CONFIG_RESET_MESON");
BUILD_ASSERT(K_MEM_VIRT_OFFSET == 0, "Meson audio DMA requires identity-mapped RAM");
BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1);
BUILD_ASSERT(DT_REG_SIZE(AUDIO_NODE) >= AUDIO_TX + 0x40U);
BUILD_ASSERT(DT_SAME_NODE(CLKC, DT_CLOCKS_CTLR_BY_NAME(AUDIO_NODE, mpll)));
BUILD_ASSERT(DT_CLOCKS_CELL_BY_NAME(AUDIO_NODE, pclk, id) == MESON_G12B_CLK_AUDIO);
BUILD_ASSERT(DT_CLOCKS_CELL_BY_NAME(AUDIO_NODE, mpll, id) == MESON_G12B_CLK_MPLL0);
PINCTRL_DT_DEFINE(AUDIO_NODE);

static bool active(const struct stream *s)
{
	return s->state == I2S_STATE_RUNNING || s->state == I2S_STATE_STOPPING;
}

static bool compatible(const struct i2s_config *a, const struct i2s_config *b)
{
	return a->frame_clk_freq == b->frame_clk_freq && a->word_size == b->word_size &&
	       a->format == b->format && a->channels == b->channels;
}

static int setup_clocks(mm_reg_t base, const struct i2s_config *cfg)
{
	const struct device *clk = DEVICE_DT_GET(CLKC);
	uint32_t hz = cfg->frame_clk_freq * MCLK_RATIO * PLL_DIV;
	uint32_t bits = cfg->channels * cfg->word_size;
	/* The serial clock needs a divider of at least two for eight 32-bit slots. */
	uint32_t scale = bits == MCLK_RATIO ? 2U : 1U;
	bool stereo = cfg->format == I2S_FMT_DATA_FORMAT_I2S;
	uint32_t high = stereo ? cfg->word_size - 1U : 0U;
	int ret;

	ret = clock_control_set_rate(clk, MPLL, (clock_control_subsys_rate_t)(uintptr_t)hz);
	if (ret != 0) {
		return ret;
	}
	ret = clock_control_on(clk, MPLL);
	if (ret != 0) {
		return ret;
	}

	/* Use master B for the formatter inputs and the external clock pads. */
	sys_write32(ENABLE | ((PLL_DIV / scale) - 1U), base + AUDIO_MCLK_B);
	sys_write32(stereo ? PHASE_FRAME | PHASE_BCLK : 0U, base + AUDIO_PHASE_B);
	sys_write32((((MCLK_RATIO * scale) / bits - 1U) << 20) | (high << 10) | (bits - 1U),
		    base + AUDIO_BCLK_B);
	sys_write32(CLOCKS_ON | CLOCK_SOURCE_B | (stereo ? BCLK_INVERT : 0U), base + AUDIO_RX_CLK);
	sys_write32(CLOCKS_ON | CLOCK_SOURCE_B | (stereo ? BCLK_INVERT : 0U), base + AUDIO_TX_CLK);
	return 0;
}

static void reset_path(mm_reg_t base, uint32_t mask)
{
	uint32_t val = sys_read32(base + AUDIO_RESET);

	sys_write32(val | mask, base + AUDIO_RESET);
	sys_write32(val & ~mask, base + AUDIO_RESET);
}

static void start_path(mm_reg_t base, struct stream *s, bool tx)
{
	mm_reg_t dma = base + (tx ? AUDIO_FRDDR : AUDIO_TODDR);
	mm_reg_t tdm = base + (tx ? AUDIO_TX : AUDIO_RX);
	uint32_t start = (uint32_t)k_mem_phys_addr(s->ring);
	uint32_t bytes = tx ? s->period_bytes : s->cfg.block_size;
	uint32_t width = s->cfg.word_size;
	uint32_t channels = s->cfg.channels;
	bool stereo = s->cfg.format == I2S_FMT_DATA_FORMAT_I2S;
	bool loop = (s->cfg.options & I2S_OPT_LOOPBACK) != 0U;
	uint32_t packing = width / 8U;
	uint32_t control = width - 1U;
	uint32_t fifo;
	uint32_t route;

	reset_path(base, tx ? RESET_TX : RESET_RX);
	if (tx) {
		/* Two bit clocks of initial skew on the G12B output path. */
		control |= (2U << 15) | ((channels - 1U) << 5);
		route = TX_ROUTE_B;
		/*
		 * TDMOUT fills its own asynchronous FIFO on enable. Keep
		 * enough bursts in FRDDR to supply that initial request.
		 */
		fifo = ((TX_DEPTH - 1U) << 24) | (1U << 16);
	} else {
		/* Capture four clocks after WS, using lane 1 on the header. */
		control |= (4U << 16) | ((loop ? RX_TDMOUT_B : RX_SOURCE_B) << 20);
		if (stereo) {
			control |= BIT(30) | BIT(25);
		}
		sys_write32(SWAP_LINEAR, tdm + 4U);
		sys_write32(BIT_MASK(channels), tdm + (loop ? 8U : 12U));
		route = RX_SYNC | (packing << 13) | (31U << 8) | ((32U - width) << 3) | RX_SOURCE_B;
		fifo = 3U << 16;
	}

	sys_write32(start, dma + DMA_START);
	sys_write32(start, dma + DMA_INITIAL);
	sys_write32(start + 2U * bytes - DMA_BURST, dma + DMA_END);
	sys_write32(bytes / DMA_BURST, dma + DMA_PERIOD);
	sys_write32(fifo | DMA_IRQ_MASK, dma + DMA_FIFO);
	sys_write32(fifo | (tx ? TX_REWIND : RX_REWIND), dma + DMA_FIFO);
	sys_write32(fifo, dma + DMA_FIFO);
	barrier_dmem_fence_full();
	sys_write32(ENABLE | (DMA_IRQS << 16) | route, dma + DMA_CONTROL);

	/* Program the output format while FRDDR prefetches the initial bursts. */
	if (tx) {
		sys_write32((stereo ? BIT(28) : 0U) | ((width - 1U) << 8) | (packing << 4),
			    tdm + 4U);
		sys_write32(SWAP_LINEAR, tdm + 8U);
		sys_write32(BIT_MASK(channels), tdm + 12U);
	}

	/* The asynchronous FIFO output reset must be released first. */
	sys_write32(control, tdm);
	sys_write32(control | FIFO_OUT, tdm);
	sys_write32(control | FIFO_OUT | FIFO_IN, tdm);
	sys_write32(control | FIFO_OUT | FIFO_IN | ENABLE, tdm);
	s->state = I2S_STATE_RUNNING;
}

static void stop_path(const struct device *dev, enum i2s_dir dir, enum i2s_state state)
{
	struct meson_data *data = dev->data;
	struct stream *s = &data->streams[dir];
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	bool tx = dir == I2S_DIR_TX;

	sys_write32(0U, base + (tx ? AUDIO_TX : AUDIO_RX));
	sys_write32(0U, base + (tx ? AUDIO_FRDDR : AUDIO_TODDR));
	if (!active(&data->streams[tx ? I2S_DIR_RX : I2S_DIR_TX])) {
		sys_write32(0U, base + AUDIO_BCLK_B);
		sys_write32(0U, base + AUDIO_MCLK_B);
	}
	s->state = state;
	k_event_post(&s->event, s->waiters);
}

static void enqueue(struct stream *s, void *block, size_t size)
{
	s->queue[(s->head + s->count) % QUEUE_SIZE] = (struct audio_block){
		.data = block,
		.size = size,
	};
	s->count++;
}

static void *dequeue(struct stream *s)
{
	void *block = s->queue[s->head].data;

	s->head = (s->head + 1U) % QUEUE_SIZE;
	s->count--;
	return block;
}

static void discard(struct stream *s)
{
	while (s->count > 0U) {
		k_mem_slab_free(s->cfg.mem_slab, dequeue(s));
	}
	s->offset = 0U;
	s->valid[0] = 0U;
	s->valid[1] = 0U;
	s->generation++;
	k_event_post(&s->event, s->waiters);
}

/*
 * Only the ISR may refill a running ring. Pack complete frames into the
 * inactive period without changing the half being read by FRDDR.
 */
static void fill_tx_period(struct stream *s, uint8_t period)
{
	uint8_t *dst = s->ring + period * s->period_bytes;
	size_t staged = s->pending + s->valid[period ^ 1U];
	size_t skip = s->offset + staged - (s->returned ? s->pending : 0U);
	size_t limit = s->period_bytes;
	size_t copied = 0U;

	if (s->stop_at > 0U) {
		limit = s->stop_at > staged ? MIN(limit, s->stop_at - staged) : 0U;
	}

	for (size_t i = 0U; i < s->count && copied < limit; i++) {
		const struct audio_block *block = &s->queue[(s->head + i) % QUEUE_SIZE];
		size_t size;

		if (skip >= block->size) {
			skip -= block->size;
			continue;
		}
		size = MIN(block->size - skip, limit - copied);
		memcpy(dst, (const uint8_t *)block->data + skip, size);
		dst += size;
		copied += size;
		skip = 0U;
	}
	s->valid[period] = copied;
	memset(dst, 0, s->period_bytes - copied);
	barrier_dmem_fence_full();
}

static bool tx_empty(const struct stream *s)
{
	return s->valid[0] == 0U && s->valid[1] == 0U;
}

static void consume_tx(struct stream *s, size_t bytes)
{
	s->offset += bytes;
	while (s->count > 0U && s->offset >= s->queue[s->head].size) {
		s->offset -= s->queue[s->head].size;
		k_mem_slab_free(s->cfg.mem_slab, dequeue(s));
	}
}

static void complete_tx(struct stream *s)
{
	if (!s->returned) {
		consume_tx(s, s->pending);
	}
	if (s->stop_at > 0U) {
		s->stop_at -= s->pending;
	}
	s->pending = s->valid[s->period];
	/* Return a complete slab early but keep its STOP boundary until it leaves TDMOUT. */
	s->returned = (s->pending > 0U) && (s->pending == s->queue[s->head].size - s->offset);
	if (s->returned) {
		consume_tx(s, s->pending);
	}
	fill_tx_period(s, s->period);
	s->period ^= 1U;
}

/*
 * The DDR cursor includes data in FRDDR and TDMOUT. TDMOUT_STAT reports
 * its asynchronous FIFO only. At output enable the formatter has already
 * taken four more bursts for 16-bit slots and five for 32-bit slots.
 */
static uint32_t tx_pipe(const struct stream *s)
{
	return s->cfg.word_size == 16U ? 4U : TX_PIPE;
}

static size_t tx_sent(const struct device *dev, const struct stream *s, mm_reg_t dma)
{
	mm_reg_t tdm = DEVICE_MMIO_GET(dev) + AUDIO_TX;
	uint32_t start = (uint32_t)k_mem_phys_addr(s->ring);
	size_t bytes = s->period_bytes;

	for (uint32_t i = 0U; i <= TX_DEPTH; i++) {
		uint32_t cursor = sys_read32(dma + DMA_CURSOR);
		uint32_t fifo = FIELD_GET(GENMASK(17, 8), sys_read32(dma + DMA_STATUS));
		uint32_t status = sys_read32(tdm + TX_STATUS);
		uint32_t queued = FIELD_GET(GENMASK(31, 29), status);
		size_t pos;
		size_t sent;

		if (cursor != sys_read32(dma + DMA_CURSOR) ||
		    fifo != FIELD_GET(GENMASK(17, 8), sys_read32(dma + DMA_STATUS))) {
			continue;
		}
		if (cursor - start >= 2U * bytes || fifo > TX_DEPTH) {
			return SIZE_MAX;
		}
		if ((status & BIT(0)) != 0U) {
			queued += tx_pipe(s);
		}
		pos = (cursor - start + (2U - s->period) * bytes - fifo * DMA_BURST) % (2U * bytes);
		/* The previous half may still be playing through the formatter. */
		pos += bytes - queued * DMA_BURST;
		sent = MIN(s->pending, pos);
		if (pos > bytes) {
			sent += MIN(s->valid[s->period], pos - bytes);
		}
		if (pos > 2U * bytes) {
			sent += MIN(s->valid[s->period ^ 1U], pos - 2U * bytes);
		}
		return sent;
	}
	return SIZE_MAX;
}

static bool stopping_block(const struct stream *s)
{
	return s->stop_at > 0U && s->stop_at <= s->pending + s->valid[s->period];
}

static void finish_stop(const struct device *dev, struct stream *s, mm_reg_t dma, bool irq)
{
	uint32_t frame_bytes = s->cfg.channels * (s->cfg.word_size / 8U);
	size_t sent = tx_sent(dev, s, dma);

	if (sent == SIZE_MAX || s->tail_irqs > TX_DEPTH + TX_AFIFO + TX_PIPE) {
		stop_path(dev, I2S_DIR_TX, I2S_STATE_ERROR);
		return;
	}
	if (sent < s->stop_at) {
		if (irq) {
			s->tail_irqs++;
			sys_write32(1U, dma + DMA_PERIOD);
		}
		return;
	}
	stop_path(dev, I2S_DIR_TX, I2S_STATE_READY);
	if (s->returned) {
		sent -= s->pending;
	}
	/* The formatter restarts at slot zero, so retain an incomplete frame. */
	consume_tx(s, sent - (s->offset + sent) % frame_bytes);
	s->valid[0] = 0U;
	s->valid[1] = 0U;
}

static void arm_stop(const struct device *dev, struct stream *s)
{
	mm_reg_t dma = DEVICE_MMIO_GET(dev) + AUDIO_FRDDR;
	size_t sent = tx_sent(dev, s, dma);
	size_t end = s->returned ? s->pending : 0U;

	if (sent == SIZE_MAX) {
		sent = 0U;
	}
	s->stop_at = end;
	for (size_t i = 0U; i < s->count && (s->stop_at == 0U || s->stop_at < sent); i++) {
		end += s->queue[(s->head + i) % QUEUE_SIZE].size;
		s->stop_at = end - s->offset;
	}

	if (stopping_block(s)) {
		size_t pos = s->stop_at + (TX_AFIFO + tx_pipe(s)) * DMA_BURST;

		if (pos > s->pending && pos - s->pending < s->period_bytes) {
			sys_write32(DIV_ROUND_UP(pos - s->pending, DMA_BURST), dma + DMA_PERIOD);
		}
		/* The counter may have reached the new threshold during STOP. */
		if ((sys_read32(DEVICE_MMIO_GET(dev) + AUDIO_TX + TX_STATUS) & BIT(0)) != 0U) {
			finish_stop(dev, s, dma, false);
		}
	}
}

/* A delayed count IRQ can refer to a period already in use again. */
static bool period_available(mm_reg_t dma, const struct stream *s, bool tx)
{
	size_t bytes = tx ? s->period_bytes : s->cfg.block_size;
	uint32_t cursor = sys_read32(dma + DMA_CURSOR);
	uint32_t start = (uint32_t)k_mem_phys_addr(s->ring);
	uint32_t active_start = start + (s->period ^ 1U) * bytes;

	/* FRDDR can already have prefetched its full depth on a count IRQ. */
	return cursor >= active_start &&
	       (tx ? cursor - active_start <= bytes / 2U : cursor - active_start < bytes / 2U);
}

static void handle_period(const struct device *dev, enum i2s_dir dir)
{
	struct meson_data *data = dev->data;
	struct stream *s = &data->streams[dir];
	struct stream *playback = &data->streams[I2S_DIR_TX];
	bool tx = dir == I2S_DIR_TX;
	mm_reg_t dma = DEVICE_MMIO_GET(dev) + (tx ? AUDIO_FRDDR : AUDIO_TODDR);
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t status = sys_read32(dma + DMA_STATUS) & DMA_IRQ_MASK;
	uint32_t fifo = sys_read32(dma + DMA_FIFO);

	sys_write32(fifo | status, dma + DMA_FIFO);
	sys_write32(fifo, dma + DMA_FIFO);
	if (!active(s) || (status & DMA_IRQS) == 0U) {
		goto out;
	}
	if ((status & DMA_ERRORS) != 0U) {
		stop_path(dev, dir, I2S_STATE_ERROR);
		goto out;
	}
	if (tx && stopping_block(s)) {
		finish_stop(dev, s, dma, true);
		goto out;
	}
	if (!period_available(dma, s, tx)) {
		stop_path(dev, dir, I2S_STATE_ERROR);
		goto out;
	}

	if (tx) {
		/* FRDDR completion precedes the last sample on the wire. */
		if (tx_empty(s)) {
			if (!s->returned) {
				consume_tx(s, s->pending);
			}
			stop_path(dev, dir,
				  s->state == I2S_STATE_STOPPING ? I2S_STATE_READY
								 : I2S_STATE_ERROR);
			goto out;
		}
		complete_tx(s);
	} else {
		void *block;

		if (s->count == QUEUE_SIZE ||
		    k_mem_slab_alloc(s->cfg.mem_slab, &block, K_NO_WAIT) != 0) {
			stop_path(dev, dir, I2S_STATE_ERROR);
			goto out;
		}
		barrier_dmem_fence_full();
		memcpy(block, s->ring + s->period * s->cfg.block_size, s->cfg.block_size);
		enqueue(s, block, s->cfg.block_size);
		s->period ^= 1U;
		/* A joint drain must capture the tail of the TX queue. */
		if (s->state == I2S_STATE_STOPPING &&
		    (!s->drain || tx_empty(playback) || !active(playback))) {
			stop_path(dev, dir, I2S_STATE_READY);
			goto out;
		}
	}
	k_event_post(&s->event, s->waiters);
out:
	k_spin_unlock(&data->lock, key);
}

static void rx_isr(const void *arg)
{
	handle_period(arg, I2S_DIR_RX);
}

static void tx_isr(const void *arg)
{
	handle_period(arg, I2S_DIR_TX);
}

static bool selected(enum i2s_dir dir, enum i2s_dir target)
{
	return dir == I2S_DIR_BOTH || dir == target;
}

static int check_config(const struct i2s_config *cfg)
{
	uint32_t channels = cfg->channels;

	if (cfg->frame_clk_freq == 0U) {
		return 0;
	}
	if (cfg->frame_clk_freq < 8000U || cfg->frame_clk_freq > 96000U ||
	    (cfg->word_size != 16U && cfg->word_size != 32U) ||
	    (cfg->format != I2S_FMT_DATA_FORMAT_I2S &&
	     cfg->format != I2S_FMT_DATA_FORMAT_PCM_SHORT) ||
	    (cfg->format == I2S_FMT_DATA_FORMAT_I2S && channels != 2U) ||
	    (channels != 2U && channels != 4U && channels != 8U) ||
	    (cfg->options & ~I2S_OPT_LOOPBACK) != 0U) {
		return -EINVAL;
	}
	if (cfg->mem_slab == NULL || cfg->block_size > cfg->mem_slab->info.block_size ||
	    cfg->block_size < 128U || cfg->block_size > CONFIG_I2S_MESON_MAX_BLOCK_SIZE ||
	    cfg->block_size % (4U * DMA_BURST) != 0U) {
		return -EINVAL;
	}
	return 0;
}

static int meson_configure(const struct device *dev, enum i2s_dir dir, const struct i2s_config *cfg)
{
	struct meson_data *data = dev->data;
	bool clear = cfg->frame_clk_freq == 0U;
	k_spinlock_key_t key;

	if ((uint32_t)dir > I2S_DIR_BOTH || check_config(cfg) != 0) {
		return -EINVAL;
	}
	key = k_spin_lock(&data->lock);

	for (uint32_t i = 0U; i < ARRAY_SIZE(data->streams); i++) {
		struct stream *s = &data->streams[i];

		if (selected(dir, i)) {
			if (s->state != I2S_STATE_READY && s->state != I2S_STATE_NOT_READY) {
				k_spin_unlock(&data->lock, key);
				return -EINVAL;
			}
			continue;
		}
		if (!clear && active(s) && !compatible(cfg, &s->cfg)) {
			k_spin_unlock(&data->lock, key);
			return -EINVAL;
		}
	}

	for (uint32_t i = 0U; i < ARRAY_SIZE(data->streams); i++) {
		struct stream *s = &data->streams[i];

		if (selected(dir, i)) {
			discard(s);
			s->cfg = *cfg;
			s->state = clear ? I2S_STATE_NOT_READY : I2S_STATE_READY;
		}
	}
	k_spin_unlock(&data->lock, key);
	return 0;
}

static enum i2s_state meson_state(const struct device *dev, enum i2s_dir dir)
{
	struct meson_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	enum i2s_state state = data->streams[dir].state;

	k_spin_unlock(&data->lock, key);
	return state;
}

static const struct i2s_config *meson_config_get(const struct device *dev, enum i2s_dir dir)
{
	struct meson_data *data = dev->data;

	if ((uint32_t)dir > I2S_DIR_TX || meson_state(dev, dir) == I2S_STATE_NOT_READY) {
		return NULL;
	}
	return &data->streams[dir].cfg;
}

static bool slab_owns(const struct k_mem_slab *slab, const void *block)
{
	uintptr_t offset = (uintptr_t)block - (uintptr_t)slab->buffer;

	return (offset < slab->info.block_size * slab->info.num_blocks) &&
	       (offset % slab->info.block_size == 0U);
}

static int transfer(const struct device *dev, enum i2s_dir dir, void **block, size_t *size,
		    struct k_mem_slab **slab)
{
	struct meson_data *data = dev->data;
	struct stream *s = &data->streams[dir];
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t generation = s->generation;
	k_timepoint_t end = sys_timepoint_calc(SYS_TIMEOUT_MS(s->cfg.timeout));
	int ret = -EIO;
	uint32_t wake;

	while (generation == s->generation && s->state != I2S_STATE_NOT_READY) {
		if (dir == I2S_DIR_TX) {
			if (s->state != I2S_STATE_READY &&
			    (s->state != I2S_STATE_RUNNING || tx_empty(s))) {
				break;
			}
			if (*block == NULL || !slab_owns(s->cfg.mem_slab, *block) || *size == 0U ||
			    *size > s->cfg.block_size ||
			    *size % (s->cfg.channels * (s->cfg.word_size / 8U)) != 0U) {
				ret = -EINVAL;
				break;
			}
			if (s->count < QUEUE_SIZE) {
				enqueue(s, *block, *size);
				ret = 0;
				break;
			}
		} else {
			if (s->count > 0U) {
				if (slab != NULL) {
					*slab = s->cfg.mem_slab;
				}
				*block = dequeue(s);
				*size = s->cfg.block_size;
				ret = 0;
				break;
			}
			if (s->state == I2S_STATE_ERROR) {
				break;
			}
		}

		if (sys_timepoint_expired(end)) {
			ret = s->cfg.timeout == 0 ? -EBUSY : -EAGAIN;
			break;
		}
		/* A new caller must not clear a pending wakeup after DROP. */
		if (s->waiters == UINT32_MAX) {
			ret = -EBUSY;
			break;
		}
		wake = BIT(find_lsb_set(~s->waiters) - 1U);
		s->waiters |= wake;
		k_event_clear(&s->event, wake);
		k_spin_unlock(&data->lock, key);
		k_event_wait(&s->event, wake, false, sys_timepoint_timeout(end));
		key = k_spin_lock(&data->lock);
		s->waiters &= ~wake;
	}
	k_spin_unlock(&data->lock, key);
	return ret;
}

static int meson_buf_get(const struct device *dev, enum i2s_dir dir, void **block, size_t *size,
			 struct k_mem_slab **slab)
{
	struct meson_data *data = dev->data;
	const struct stream *tx = &data->streams[I2S_DIR_TX];
	int32_t timeout;
	k_spinlock_key_t key;

	if (dir == I2S_DIR_RX) {
		return transfer(dev, dir, block, size, slab);
	}

	/* Allocation may block across reconfiguration. Recheck ownership at enqueue. */
	key = k_spin_lock(&data->lock);
	if (tx->state == I2S_STATE_NOT_READY) {
		k_spin_unlock(&data->lock, key);
		return -EIO;
	}
	if (*size > tx->cfg.block_size) {
		k_spin_unlock(&data->lock, key);
		return -EINVAL;
	}
	*slab = tx->cfg.mem_slab;
	timeout = tx->cfg.timeout;
	k_spin_unlock(&data->lock, key);

	return k_mem_slab_alloc(*slab, block, SYS_TIMEOUT_MS(timeout));
}

static int meson_read(const struct device *dev, void **block, size_t *size)
{
	return transfer(dev, I2S_DIR_RX, block, size, NULL);
}

static int meson_write(const struct device *dev, void *block, size_t size)
{
	return transfer(dev, I2S_DIR_TX, &block, &size, NULL);
}

static bool can_trigger(const struct stream *s, enum i2s_trigger_cmd cmd)
{
	switch (cmd) {
	case I2S_TRIGGER_START:
		return s->state == I2S_STATE_READY;
	case I2S_TRIGGER_STOP:
	case I2S_TRIGGER_DRAIN:
		return s->state == I2S_STATE_RUNNING;
	case I2S_TRIGGER_DROP:
		return s->state != I2S_STATE_NOT_READY;
	case I2S_TRIGGER_PREPARE:
		return s->state == I2S_STATE_ERROR;
	default:
		return false;
	}
}

static int start_streams(const struct device *dev, enum i2s_dir dir)
{
	struct meson_data *data = dev->data;
	struct stream *rx = &data->streams[I2S_DIR_RX];
	struct stream *tx = &data->streams[I2S_DIR_TX];
	bool capture = selected(dir, I2S_DIR_RX);
	bool playback = selected(dir, I2S_DIR_TX);
	bool first = !active(rx) && !active(tx);
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	int ret;

	if (playback && tx->count == 0U) {
		return -EIO;
	}
	if ((!first || dir == I2S_DIR_BOTH) && !compatible(&rx->cfg, &tx->cfg)) {
		return -EINVAL;
	}
	if (first) {
		ret = setup_clocks(base, playback ? &tx->cfg : &rx->cfg);
		if (ret != 0) {
			return ret;
		}
	}
	if (playback) {
		size_t remaining = tx->queue[tx->head].size - tx->offset;

		tx->period = 0U;
		tx->valid[1] = 0U;
		/* Keep both halves aligned to the two-burst refill threshold. */
		if (remaining < 2U * TX_MIN_SIZE || remaining % (4U * DMA_BURST) != 0U) {
			tx->period_bytes = MAX(TX_MIN_SIZE, ROUND_UP(remaining, 2U * DMA_BURST));
		} else {
			tx->period_bytes = remaining / 2U;
		}
		tx->tail_irqs = 0U;
		tx->pending = 0U;
		tx->returned = false;
		tx->stop_at = 0U;
		fill_tx_period(tx, 0U);
		fill_tx_period(tx, 1U);
		start_path(base, tx, true);
	}
	if (capture) {
		rx->period = 0U;
		start_path(base, rx, false);
	}
	if (first) {
		sys_write32(sys_read32(base + AUDIO_BCLK_B) | CLOCKS_ON, base + AUDIO_BCLK_B);
	}
	return 0;
}

static int meson_trigger(const struct device *dev, enum i2s_dir dir, enum i2s_trigger_cmd cmd)
{
	struct meson_data *data = dev->data;
	k_spinlock_key_t key;
	int ret = 0;

	if ((uint32_t)dir > I2S_DIR_BOTH || (uint32_t)cmd > I2S_TRIGGER_PREPARE) {
		return -EINVAL;
	}
	key = k_spin_lock(&data->lock);
	for (uint32_t i = 0U; i < ARRAY_SIZE(data->streams); i++) {
		if (selected(dir, i) && !can_trigger(&data->streams[i], cmd)) {
			ret = -EIO;
			goto out;
		}
	}
	if (cmd == I2S_TRIGGER_START) {
		ret = start_streams(dev, dir);
		goto out;
	}
	for (uint32_t i = 0U; i < ARRAY_SIZE(data->streams); i++) {
		struct stream *s = &data->streams[i];

		if (!selected(dir, i)) {
			continue;
		}
		if (cmd == I2S_TRIGGER_STOP || cmd == I2S_TRIGGER_DRAIN) {
			s->state = I2S_STATE_STOPPING;
			s->drain = cmd == I2S_TRIGGER_DRAIN && dir != I2S_DIR_RX;
			if (i == I2S_DIR_TX && !s->drain) {
				arm_stop(dev, s);
			}
			k_event_post(&s->event, s->waiters);
		} else {
			stop_path(dev, i, I2S_STATE_READY);
			discard(s);
		}
	}
out:
	k_spin_unlock(&data->lock, key);
	return ret;
}

static int meson_init(const struct device *dev)
{
	static uint8_t __nocache __aligned(DMA_BURST)
	rings[2][2U * ROUND_UP(CONFIG_I2S_MESON_MAX_BLOCK_SIZE, DMA_BURST)];
	const struct device *clk = DEVICE_DT_GET(CLKC);
	const struct reset_dt_spec reset = RESET_DT_SPEC_GET(AUDIO_NODE);
	const struct device *hhi = DEVICE_DT_GET(DT_PARENT(CLKC));
	struct meson_data *data = dev->data;
	mm_reg_t base;
	int ret;

	if (!device_is_ready(clk)) {
		LOG_ERR_DEVICE_NOT_READY(clk);
		return -ENODEV;
	}
	if (!device_is_ready(hhi)) {
		LOG_ERR_DEVICE_NOT_READY(hhi);
		return -ENODEV;
	}
	if (!device_is_ready(reset.dev)) {
		LOG_ERR_DEVICE_NOT_READY(reset.dev);
		return -ENODEV;
	}
	if (k_mem_phys_addr(rings) > UINT32_MAX - (sizeof(rings) - 1U)) {
		return -ERANGE;
	}
	for (uint32_t i = 0U; i < ARRAY_SIZE(data->streams); i++) {
		data->streams[i].ring = rings[i];
		k_event_init(&data->streams[i].event);
	}

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);
	ret = syscon_update_bits(hhi, HHI_MEM_PD0, AUDIO_MEMORY, 0U);
	if (ret != 0) {
		return ret;
	}
	ret = clock_control_on(clk, PCLK);
	if (ret != 0) {
		return ret;
	}

	ret = reset_line_toggle_dt(&reset);
	if (ret != 0) {
		return ret;
	}
	sys_write32(sys_read32(base + AUDIO_GATE) | GATES_B, base + AUDIO_GATE);
	reset_path(base, RESET_RX | RESET_TX | BIT(20));
	sys_write32(0U, base + AUDIO_BCLK_B);
	sys_write32(0U, base + AUDIO_MCLK_B);
	sys_write32(ENABLE | BIT(4) | BIT(0), base + AUDIO_ARB);
	sys_write32((sys_read32(base + AUDIO_PAD_MCLK) & ~GENMASK(2, 0)) | 1U,
		    base + AUDIO_PAD_MCLK);
	sys_write32((sys_read32(base + AUDIO_PAD_SERIAL) & ~(GENMASK(22, 20) | GENMASK(6, 4))) |
			    BIT(20) | BIT(4),
		    base + AUDIO_PAD_SERIAL);

	ret = pinctrl_apply_state(PINCTRL_DT_DEV_CONFIG_GET(AUDIO_NODE), PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		return ret;
	}

	IRQ_CONNECT(DT_IRQN_BY_NAME(AUDIO_NODE, rx), DT_IRQ_BY_NAME(AUDIO_NODE, rx, priority),
		    rx_isr, DEVICE_DT_GET(AUDIO_NODE), DT_IRQ_BY_NAME(AUDIO_NODE, rx, flags));
	IRQ_CONNECT(DT_IRQN_BY_NAME(AUDIO_NODE, tx), DT_IRQ_BY_NAME(AUDIO_NODE, tx, priority),
		    tx_isr, DEVICE_DT_GET(AUDIO_NODE), DT_IRQ_BY_NAME(AUDIO_NODE, tx, flags));
	irq_enable(DT_IRQN_BY_NAME(AUDIO_NODE, rx));
	irq_enable(DT_IRQN_BY_NAME(AUDIO_NODE, tx));
	return 0;
}

static DEVICE_API(i2s, meson_api) = {
	.configure = meson_configure,
	.buf_get = meson_buf_get,
	.config_get = meson_config_get,
	.get_state = meson_state,
	.read = meson_read,
	.write = meson_write,
	.trigger = meson_trigger,
};

static struct meson_data tdm_b_data;
static const struct meson_config tdm_b_config = {
	DEVICE_MMIO_ROM_INIT(AUDIO_NODE),
};

DEVICE_DT_DEFINE(AUDIO_NODE, meson_init, NULL, &tdm_b_data, &tdm_b_config, POST_KERNEL,
		 CONFIG_I2S_INIT_PRIORITY, &meson_api);
