/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_g12a_ao_cec

#include <errno.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_string_conv.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* AO CEC-B register window */
#define DIVISORS     0x00U
#define DIV_DUAL     BIT(28)
#define DIV_GATES    (BIT(31) | BIT(30))
#define COUNTERS     0x04U
#define CONTROL      0x08U
#define CORE_RESET   BIT(0)
#define CORE_CLOCKS  (BIT(1) | BIT(3))
#define FILTER_7US   (BIT(8) | (7U << 12))
#define PORT         0x0cU
#define PORT_WRITE   BIT(16)
#define PORT_BUSY    BIT(23)
#define IRQ_ENABLE   0x10U
#define IRQ_CLEAR    0x14U
#define IRQ_STATUS   0x18U
#define TX_DONE      BIT(0)
#define RX_READY     BIT(1)
#define TX_NACK      BIT(2)
#define TX_COLLISION BIT(3)
#define TX_ERROR     BIT(4)
#define RX_ERROR     BIT(5)
#define TX_EVENTS    (TX_DONE | TX_NACK | TX_COLLISION | TX_ERROR)
#define RX_EVENTS    (RX_READY | RX_ERROR)

/* Indirect byte registers */
#define COMMAND       0x00U
#define SEND          BIT(0)
#define NEW_INITIATOR BIT(1)
#define ADDR_LOW      0x05U
#define ADDR_HIGH     0x06U
#define TX_LENGTH     0x07U
#define RX_LENGTH     0x08U
#define TX_BUFFER     0x10U
#define RX_BUFFER     0x20U
#define RX_LOCK       0x30U
#define FRAME_SIZE    16U
#define BROADCAST     15U

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1);
BUILD_ASSERT(DT_INST_REG_SIZE(0) >= IRQ_STATUS + 4U, "Incomplete CEC register window");
BUILD_ASSERT(DT_PROP(DT_INST_CLOCKS_CTLR_BY_NAME(0, oscin), clock_frequency) == 24000000U);
PINCTRL_DT_INST_DEFINE(0);

struct cec_config {
	DEVICE_MMIO_ROM;
};

struct cec_data {
	DEVICE_MMIO_RAM;
	struct k_mutex lock;
};

static int port_access(mm_reg_t base, uint32_t request, uint8_t *result)
{
	mm_reg_t port = base + PORT;

	if (!WAIT_FOR((sys_read32(port) & PORT_BUSY) == 0U, 1000U, k_busy_wait(5U))) {
		return -ETIMEDOUT;
	}
	sys_write32(request, port);
	if (!WAIT_FOR((sys_read32(port) & PORT_BUSY) == 0U, 1000U, k_busy_wait(5U))) {
		return -ETIMEDOUT;
	}
	if (result != NULL) {
		*result = (uint8_t)(sys_read32(port) >> 24);
	}
	return 0;
}

static int write_byte(mm_reg_t base, uint8_t reg, uint8_t val)
{
	return port_access(base, PORT_WRITE | ((uint32_t)val << 8) | reg, NULL);
}

static int set_address(mm_reg_t base, uint8_t address)
{
	uint16_t mask = BIT(address) | BIT(BROADCAST);
	int ret;

	/* Release the previous address before acknowledging a different one. */
	if (address < 8U) {
		ret = write_byte(base, ADDR_HIGH, BIT(7));
		if (ret != 0) {
			return ret;
		}
		return write_byte(base, ADDR_LOW, (uint8_t)mask);
	}

	ret = write_byte(base, ADDR_LOW, 0U);

	if (ret != 0) {
		return ret;
	}
	return write_byte(base, ADDR_HIGH, (uint8_t)(mask >> 8));
}

static uint32_t poll_events(mm_reg_t base, uint32_t mask, uint32_t timeout_ms)
{
	k_timepoint_t end = sys_timepoint_calc(K_MSEC(timeout_ms));

	while (true) {
		uint32_t events = sys_read32(base + IRQ_STATUS) & mask;

		if (events != 0U) {
			sys_write32(events, base + IRQ_CLEAR);
			return events;
		}
		if (sys_timepoint_expired(end)) {
			return 0U;
		}
		k_msleep(1);
	}
}

static int transmit(mm_reg_t base, const uint8_t *frame, uint8_t len)
{
	uint8_t lock;
	uint8_t ctrl;
	uint32_t events;
	int ret = port_access(base, RX_LOCK, &lock);

	if (ret != 0) {
		return ret;
	}
	ret = port_access(base, COMMAND, &ctrl);
	if (ret != 0) {
		return ret;
	}
	if (((lock & BIT(0)) != 0U) || ((ctrl & SEND) != 0U)) {
		return -EBUSY;
	}

	for (uint8_t i = 0U; i < len; i++) {
		ret = write_byte(base, TX_BUFFER + i, frame[i]);
		if (ret != 0) {
			return ret;
		}
	}
	ret = write_byte(base, TX_LENGTH, len);
	if (ret != 0) {
		return ret;
	}

	sys_write32(TX_EVENTS, base + IRQ_CLEAR);
	ret = write_byte(base, COMMAND, SEND | NEW_INITIATOR);
	if (ret != 0) {
		return ret;
	}

	/* A maximum-length frame needs about 400 ms including bus idle time. */
	events = poll_events(base, TX_EVENTS, 1000U);
	if (events == TX_DONE) {
		return 0;
	}
	ret = write_byte(base, COMMAND, 0U);
	if (ret != 0) {
		return ret;
	}
	ret = write_byte(base, TX_LENGTH, 0U);
	if (ret != 0) {
		return ret;
	}

	if ((events & TX_COLLISION) != 0U) {
		return -EAGAIN;
	}
	if ((events & TX_NACK) != 0U) {
		return -ENXIO;
	}
	return events == 0U ? -ETIMEDOUT : -EIO;
}

static int receive(mm_reg_t base, uint8_t *frame, uint8_t *len, uint32_t timeout_ms)
{
	uint8_t lock;
	uint32_t events;
	int ret = port_access(base, RX_LOCK, &lock);
	int unlock;

	if (ret != 0) {
		return ret;
	}

	/* A failed unlock can leave a frame pending after its event was cleared. */
	bool pending = (lock & BIT(0)) != 0U;

	events = poll_events(base, RX_EVENTS, pending ? 0U : timeout_ms);
	if (!pending && (events == 0U)) {
		return -ETIMEDOUT;
	}
	if ((events & RX_ERROR) != 0U) {
		ret = -EIO;
	} else {
		ret = port_access(base, RX_LENGTH, len);
		if ((ret == 0) && ((*len == 0U) || (*len > FRAME_SIZE))) {
			ret = -EMSGSIZE;
		}
		for (uint8_t i = 0U; (ret == 0) && (i < *len); i++) {
			ret = port_access(base, RX_BUFFER + i, &frame[i]);
		}
	}
	unlock = write_byte(base, RX_LOCK, 0U);
	return ret != 0 ? ret : unlock;
}

static int cec_init(const struct device *dev)
{
	struct cec_data *data = dev->data;
	mm_reg_t base;
	int ret = pinctrl_apply_state(PINCTRL_DT_INST_DEV_CONFIG_GET(0), PINCTRL_STATE_DEFAULT);

	if (ret != 0) {
		return ret;
	}

	ret = k_mutex_init(&data->lock);
	if (ret != 0) {
		return ret;
	}
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);
	sys_write32(0U, base + IRQ_ENABLE);
	sys_write32(CORE_RESET, base + CONTROL);

	/* Eight /733 and eleven /732 periods yield 32.768 kHz from 24 MHz. */
	uint32_t divider = DIV_DUAL | (731U << 12) | 732U;

	sys_write32(divider, base + DIVISORS);
	sys_write32((10U << 12) | 7U, base + COUNTERS);
	sys_write32(divider | DIV_GATES, base + DIVISORS);
	sys_write32(CORE_RESET | CORE_CLOCKS | FILTER_7US, base + CONTROL);
	k_busy_wait(100U);
	sys_write32(CORE_CLOCKS | FILTER_7US, base + CONTROL);
	k_busy_wait(100U);

	/* Latch completion events for polling. Leave the GIC interrupt disabled. */
	sys_write32(TX_EVENTS | RX_EVENTS, base + IRQ_CLEAR);
	sys_write32(TX_EVENTS | RX_EVENTS, base + IRQ_ENABLE);
	ret = set_address(base, BROADCAST);
	if (ret != 0) {
		sys_write32(0U, base + IRQ_ENABLE);
		sys_write32(CORE_RESET, base + CONTROL);
		sys_write32(0U, base + DIVISORS);
		return ret;
	}
	return 0;
}

static const struct cec_config config = {DEVICE_MMIO_ROM_INIT(DT_DRV_INST(0))};
static struct cec_data state;

DEVICE_DT_INST_DEFINE(0, cec_init, NULL, &state, &config, POST_KERNEL,
		      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);

static int command(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *dev = DEVICE_DT_INST_GET(0);
	mm_reg_t base;
	uint8_t frame[FRAME_SIZE];
	uint8_t len = 0U;
	int err = 0;
	int ret;

	if (!device_is_ready(dev)) {
		shell_error(sh, "CEC controller unavailable");
		return -ENODEV;
	}
	base = DEVICE_MMIO_GET(dev);
	ret = k_mutex_lock(&state.lock, K_NO_WAIT);
	if (ret != 0) {
		shell_error(sh, "CEC controller busy");
		return ret;
	}

	ret = -EINVAL;
	if ((strcmp(argv[1], "tx") == 0) && (argc == 3U)) {
		size_t chars = strlen(argv[2]);

		if ((chars > 0U) && ((chars % 2U) == 0U) && (chars <= sizeof(frame) * 2U)) {
			len = hex2bin(argv[2], chars, frame, sizeof(frame));
			if (len != 0U) {
				ret = transmit(base, frame, len);
			}
		}
	} else if ((strcmp(argv[1], "addr") == 0) && (argc == 3U)) {
		unsigned long addr = shell_strtoul(argv[2], 10, &err);

		if ((err == 0) && (addr <= BROADCAST)) {
			ret = set_address(base, addr);
		}
	} else if (strcmp(argv[1], "rx") == 0) {
		unsigned long ms = argc == 3U ? shell_strtoul(argv[2], 10, &err) : 1000U;

		if ((err == 0) && (ms <= 5000U)) {
			ret = receive(base, frame, &len, ms);
			if (ret == 0) {
				char hex[FRAME_SIZE * 2U + 1U];

				(void)bin2hex(frame, len, hex, sizeof(hex));
				shell_print(sh, "RX %s", hex);
			}
		}
	} else {
		shell_help(sh);
	}
	(void)k_mutex_unlock(&state.lock);

	switch (ret) {
	case 0:
		if (strcmp(argv[1], "rx") != 0) {
			shell_print(sh, "CEC OK");
		}
		break;
	case -ENXIO:
		shell_error(sh, "CEC NACK");
		break;
	case -EAGAIN:
		shell_error(sh, "CEC arbitration lost");
		break;
	case -EBUSY:
		shell_error(sh, "CEC busy, check for pending RX");
		break;
	default:
		shell_error(sh, "CEC error %d", ret);
		break;
	}
	return ret;
}

SHELL_CMD_ARG_REGISTER(cec, NULL, "addr <0..15> | tx <1..16 bytes as hex> | rx [0..5000 ms]",
		       command, 2, 1);
