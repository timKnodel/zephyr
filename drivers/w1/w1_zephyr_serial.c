/*
 * Copyright (c) 2022 Thomas Stranger
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_w1_serial

/**
 * @brief 1-Wire bus controller driver using Zephyr serial interface.
 *
 * This driver implements the 1-Wire interface using an uart.
 * The driver uses a uart peripheral with a baudrate of 115.2 kBd to send
 * and receive data bits and a baurade of 9.6 kBd for peripheral reset and
 * presence detection as suggested for normal speed operating mode in:
 * https://www.analog.com/en/resources/technical-articles/using-a-uart-to-implement-a-1wire-bus-master.html
 * For overdrive speed communication baudrates of 1 MBd and 115.2 kBd
 * are used, respectively.
 */

#include <stdint.h>
#include <stdbool.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/w1.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(w1_serial, CONFIG_W1_LOG_LEVEL);

#define W1_SERIAL_READ_REQ_BYTE 0xFF
#define W1_SERIAL_BIT_1         0xFF
#define W1_SERIAL_BIT_0         0x00

/* Standard speed signal parameters:
 * RST: t_RSTL=520us; t_slot=1041us
 * DATA: t_low1=8.68us; t_low0=78.1us; t_slot=86.8us
 */
#define W1_SERIAL_STD_RESET_BYTE 0xF0
#define W1_SERIAL_STD_RESET_BAUD 9600u
#define W1_SERIAL_STD_DATA_BAUD  115200u

struct w1_serial_config {
	/** w1 controller config, common to all drivers */
	struct w1_controller_config controller_config;
	/** UART device used for 1-Wire communication */
	const struct device *uart_dev;
	/** Baud rate for overdrive speed read bit slots */
	uint32_t od_read_baud;
	/** Baud rate for overdrive speed write-0 bit slots */
	uint32_t od_write0_baud;
	/** Baud rate for overdrive speed write-1 bit slots */
	uint32_t od_write1_baud;
	/** Baud rate for overdrive speed reset/presence detection */
	uint32_t od_reset_baud;
	/** UART byte transmitted for an overdrive speed reset pulse */
	uint8_t od_reset_byte;
	/** First UART RX data bit index (0..7) checked during overdrive read slots */
	uint8_t od_read_sample_bit_start;
	/** Recovery delay (us) before transmitting reset pulse */
	uint32_t pre_reset_recovery_us;
	/** Recovery delay (us) after each 1-Wire slot (reset or bit) byte is received */
	uint32_t slot_recovery_us;
};

struct w1_serial_data {
	/** w1 controller data, common to all drivers */
	struct w1_controller_data controller_data;
	struct uart_config uart_cfg;
	bool overdrive_active;
};

static int w1_serial_set_baud(const struct device *dev, uint32_t baud, bool force)
{
	const struct w1_serial_config *cfg = dev->config;
	struct w1_serial_data *data = dev->data;
	const uint32_t prev_baud = data->uart_cfg.baudrate;
	struct uart_config uart_cfg;

	if (!force && prev_baud == baud) {
		return 0;
	}

	if (prev_baud > 0U) {
		/*
		 * Wait one bit period at the previous baud rate before
		 * reconfiguring the UART, as uart_poll_in() returns mid-stop-bit
		 * (~9.5T) while the transmitter is still shifting out the second
		 * half of the stop bit.
		 */
		k_busy_wait(DIV_ROUND_UP(USEC_PER_SEC, prev_baud));
	}

	uart_cfg = data->uart_cfg;
	uart_cfg.baudrate = baud;
	if (uart_configure(cfg->uart_dev, &uart_cfg) != 0) {
		LOG_ERR("Failed to set baud rate %u", baud);
		data->uart_cfg.baudrate = 0U;
		return -EIO;
	}

	data->uart_cfg.baudrate = baud;
	return 0;
}

/*
 * Concurrently transmits and receives one 1-Wire bit
 * by sending and receiving one uart byte
 */
static int serial_tx_rx(const struct device *dev, uint8_t tx_byte, uint8_t *rx_byte,
			uint32_t timeout, uint32_t baud)
{
	const struct w1_serial_config *cfg = dev->config;
	k_timepoint_t end;
	uint8_t dummy;
	int ret;

	__ASSERT_NO_MSG(rx_byte != NULL);

	if (w1_serial_set_baud(dev, baud, false) != 0) {
		return -EIO;
	}

	while (uart_poll_in(cfg->uart_dev, &dummy) == 0) {
		/* poll in any buffered data */
	}

	uart_poll_out(cfg->uart_dev, tx_byte);
	end = sys_timepoint_calc(K_USEC(timeout));

	do {
		ret = uart_poll_in(cfg->uart_dev, rx_byte);
	} while (ret != 0 && !sys_timepoint_expired(end));

	if (ret != 0) {
		return ret;
	}

	if (cfg->slot_recovery_us > 0U) {
		k_busy_wait(cfg->slot_recovery_us);
	}

	return 0;
}

static int w1_serial_reset_bus(const struct device *dev)
{
	const struct w1_serial_config *cfg = dev->config;
	struct w1_serial_data *data = dev->data;
	const uint8_t reset_byte_tx =
		data->overdrive_active ? cfg->od_reset_byte : W1_SERIAL_STD_RESET_BYTE;
	const uint32_t reset_baud =
		data->overdrive_active ? cfg->od_reset_baud : W1_SERIAL_STD_RESET_BAUD;
	uint8_t reset_byte_rx = 0;
	/* reset uses 115200/9600=12 slower baudrate,
	 * adjust timeout accordingly, also valid for overdrive speed.
	 */
	const uint32_t reset_timeout = CONFIG_W1_ZEPHYR_SERIAL_BIT_TIMEOUT * 12;

	/*
	 * Force reconfigure before pre_reset_recovery_us in case the UART was
	 * reconfigured externally.
	 */
	if (w1_serial_set_baud(dev, reset_baud, true) != 0) {
		return -EIO;
	}

	if (cfg->pre_reset_recovery_us > 0U) {
		k_usleep(cfg->pre_reset_recovery_us);
	}

	if (serial_tx_rx(dev, reset_byte_tx, &reset_byte_rx, reset_timeout, reset_baud) < 0) {
		LOG_ERR("tx_rx_error reset_present");
		return -EIO;
	}

	/* At least 1 device is present on bus if reset_byte_rx is different
	 * from reset_byte_tx (which varies depending on standard or overdrive mode).
	 * Bus is probably shorted if reset_byte_rx is 0x00.
	 */
	return (reset_byte_rx != reset_byte_tx) && (reset_byte_rx != 0x00);
}

static int w1_serial_read_bit(const struct device *dev)
{
	const struct w1_serial_config *cfg = dev->config;
	const struct w1_serial_data *data = dev->data;
	const uint32_t baud = data->overdrive_active ? cfg->od_read_baud : W1_SERIAL_STD_DATA_BAUD;
	uint8_t rx_bit;

	if (serial_tx_rx(dev, W1_SERIAL_READ_REQ_BYTE, &rx_bit, CONFIG_W1_ZEPHYR_SERIAL_BIT_TIMEOUT,
			 baud) != 0) {
		return -EIO;
	}

	if (data->overdrive_active) {
		return (rx_bit | BIT_MASK(cfg->od_read_sample_bit_start)) ==
		       W1_SERIAL_READ_REQ_BYTE;
	}

	return rx_bit == W1_SERIAL_READ_REQ_BYTE;
}

static int w1_serial_write_bit(const struct device *dev, const bool bit)
{
	const struct w1_serial_config *cfg = dev->config;
	const struct w1_serial_data *data = dev->data;
	uint32_t baud = W1_SERIAL_STD_DATA_BAUD;
	uint8_t tx_bit;
	uint8_t rx_bit;

	if (data->overdrive_active) {
		baud = bit ? cfg->od_write1_baud : cfg->od_write0_baud;
	}

	tx_bit = bit ? W1_SERIAL_BIT_1 : W1_SERIAL_BIT_0;

	if (serial_tx_rx(dev, tx_bit, &rx_bit, CONFIG_W1_ZEPHYR_SERIAL_BIT_TIMEOUT, baud) != 0) {
		return -EIO;
	}
	return 0;
}

static int w1_serial_read_byte(const struct device *dev)
{
	uint8_t rx_byte = 0U;

	for (int i = 0; i < 8; ++i) {
		int bit = w1_serial_read_bit(dev);

		if (bit < 0) {
			return bit;
		}
		rx_byte |= (uint8_t)bit << i;
	}

	return rx_byte;
}

static int w1_serial_write_byte(const struct device *dev, const uint8_t byte)
{
	for (int i = 0; i < 8; ++i) {
		if (w1_serial_write_bit(dev, (byte & (1 << i)) != 0) != 0) {
			return -EIO;
		}
	}
	return 0;
}

static int w1_serial_configure(const struct device *dev, enum w1_settings_type type, uint32_t value)
{
	struct w1_serial_data *data = dev->data;

	switch (type) {
	case W1_SETTING_SPEED:
		data->overdrive_active = (value != 0U);
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int w1_serial_init(const struct device *dev)
{
	const struct w1_serial_config *cfg = dev->config;
	struct w1_serial_data *data = dev->data;

	k_mutex_init(&data->controller_data.bus_lock);

	if (!device_is_ready(cfg->uart_dev)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->uart_dev);
		return -ENODEV;
	}

	data->uart_cfg.baudrate = W1_SERIAL_STD_DATA_BAUD;
	data->uart_cfg.parity = UART_CFG_PARITY_NONE;
	data->uart_cfg.data_bits = UART_CFG_DATA_BITS_8;
	data->uart_cfg.stop_bits = UART_CFG_STOP_BITS_1;
	data->uart_cfg.flow_ctrl = UART_CFG_FLOW_CTRL_NONE;

	if (uart_configure(cfg->uart_dev, &data->uart_cfg) != 0) {
		LOG_ERR("Failed to configure UART");
		return -EINVAL;
	}

	data->overdrive_active = false;

	LOG_DBG("w1-serial initialized, with %d peripheral devices",
		cfg->controller_config.peripheral_count);
	return 0;
}

static DEVICE_API(w1, w1_serial_driver_api) = {
	.reset_bus = w1_serial_reset_bus,
	.read_bit = w1_serial_read_bit,
	.write_bit = w1_serial_write_bit,
	.read_byte = w1_serial_read_byte,
	.write_byte = w1_serial_write_byte,
	.configure = w1_serial_configure,
};

#define W1_ZEPHYR_SERIAL_OD_BAUD(inst, prop)                                                       \
	DT_INST_PROP_OR(inst, prop, DT_INST_PROP(inst, overdrive_data_baud))

#define W1_ZEPHYR_SERIAL_INIT(inst)                                                                \
	static const struct w1_serial_config w1_serial_cfg_##inst = {                              \
		.uart_dev = DEVICE_DT_GET(DT_INST_BUS(inst)),                                      \
		.controller_config.peripheral_count = W1_INST_PERIPHERAL_COUNT(inst),              \
		.od_read_baud = W1_ZEPHYR_SERIAL_OD_BAUD(inst, overdrive_read_baud),               \
		.od_write0_baud = W1_ZEPHYR_SERIAL_OD_BAUD(inst, overdrive_write0_baud),           \
		.od_write1_baud = W1_ZEPHYR_SERIAL_OD_BAUD(inst, overdrive_write1_baud),           \
		.od_reset_baud = DT_INST_PROP(inst, overdrive_reset_baud),                         \
		.od_reset_byte = DT_INST_PROP(inst, overdrive_reset_byte),                         \
		.od_read_sample_bit_start = DT_INST_PROP(inst, overdrive_read_sample_bit_start),   \
		.pre_reset_recovery_us = DT_INST_PROP(inst, pre_reset_recovery_us),                \
		.slot_recovery_us = DT_INST_PROP(inst, slot_recovery_us),                          \
	};                                                                                         \
	static struct w1_serial_data w1_serial_data_##inst = {};                                   \
	DEVICE_DT_INST_DEFINE(inst, &w1_serial_init, NULL, &w1_serial_data_##inst,                 \
			      &w1_serial_cfg_##inst, POST_KERNEL, CONFIG_W1_INIT_PRIORITY,         \
			      &w1_serial_driver_api);

DT_INST_FOREACH_STATUS_OKAY(W1_ZEPHYR_SERIAL_INIT)
