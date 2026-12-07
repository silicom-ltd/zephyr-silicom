/*
 * Copyright (c) 2026 Silicom Connectivity Solutions, Ltd
 * Copyright (c) 2020 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT x86_peci_temp

#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/peci.h>
#include <zephyr/pm/device.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(x86_peci_temp, CONFIG_X86_PECI_TEMP_LOG_LEVEL);

#define PECI_HOST_ADDR		0x30u
#define PECI_CONFIGINDEX_TJMAX	16u
#define PECI_CONFIGHOSTID	0u
#define PECI_CONFIGPARAM	0u

/*
 * -EBADMSG from sample_fetch means the CPU's reply was not a usable
 * temperature. Two cases, told apart by channel_get:
 *  - error code (0x8000-0x81FF): channel_get returns this safe value, so a
 *    consumer can choose to use it (e.g. the LM75 target) instead of its
 *    own no-reading fallback;
 *  - bad FCS: channel_get returns -ENODATA; there is no value to serve.
 * After any other error channel_get also returns -ENODATA.
 */
#define PECI_SAFE_TEMP		72

/*
 * TjMax outside this range is treated as a bad reply. Intel client parts
 * report 85-110 C; this only rejects garbage (0, 0xFF, ...).
 */
#define PECI_TJMAX_MIN		60u
#define PECI_TJMAX_MAX		130u

/*
 * GetTemp() replies 0x8000-0x81FF are error codes, not temperatures:
 * 0x8000 general sensor error, 0x8001 reserved, 0x8002 underflow,
 * 0x8003-0x81FF reserved (Zephyr's peci.h names 0x8003 "overflow").
 * Intel's EC code (ecfw-zephyr drivers/peci_hub.c) checks only 0x8000,
 * 0x8002 and 0x8003; the whole range is rejected here, as Linux does
 * (drivers/hwmon/peci/cputemp.c, dts_valid()). Converted as temperatures
 * these replies read about -412 C.
 */
#define PECI_GET_TEMP_ERR_FIRST	0x8000u
#define PECI_GET_TEMP_ERR_LAST	0x81FFu


struct peci_dev_config {
	const struct device *peci_dev;
};

struct x86_peci_temp_data {
	const struct device *dev;
	struct k_work_delayable peci_check_work;
	bool cpu_up;
	/* Set once by peci_ping(); TjMax doesn't change across host power cycles */
	bool tjmax_valid;
	uint8_t tjmax;
	float temp_out;
	/* temp_out holds a value from the last fetch (reading or safe value) */
	bool temp_valid;
	/* Last reading was at or above TjMax (logged once per episode) */
	bool at_tjmax;
};

static int peci_get_tjmax(const struct device *dev, uint8_t *tjmax);

/*
 * PECI FCS: CRC-8, polynomial x^8 + x^2 + x + 1 (0x07), initial value 0,
 * MSB first. The read FCS covers the read data bytes only; a client that
 * aborts sends it inverted, which also fails this check.
 */
static uint8_t peci_fcs(const uint8_t *buf, size_t len)
{
	uint8_t crc = 0;

	for (size_t i = 0; i < len; i++) {
		crc ^= buf[i];
		for (int bit = 0; bit < 8; bit++) {
			crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
		}
	}

	return crc;
}

/* Zephyr PECI drivers store the read FCS at rx_buffer.buf[rx_buffer.len] */
static bool peci_rx_fcs_ok(const struct peci_msg *packet)
{
	uint8_t rx_fcs = packet->rx_buffer.buf[packet->rx_buffer.len];
	uint8_t calc = peci_fcs(packet->rx_buffer.buf, packet->rx_buffer.len);

	if (rx_fcs != calc) {
		LOG_ERR("PECI cmd 0x%02x bad FCS: got 0x%02x, expected 0x%02x",
			packet->cmd_code, rx_fcs, calc);
		return false;
	}

	return true;
}

/*
 * Runs in the system workqueue thread, not ISR context (unlike the k_timer
 * expiry function this replaces), so peci_get_tjmax() is free to block.
 * Reschedules itself once a second until a valid TjMax is read, then stops.
 */
static void peci_ping(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct x86_peci_temp_data *data =
		CONTAINER_OF(dwork, struct x86_peci_temp_data, peci_check_work);
	const struct peci_dev_config *config = data->dev->config;
	int ret;

	ret = peci_get_tjmax(config->peci_dev, &data->tjmax);

	if (ret != 0) {
		k_work_reschedule(dwork, K_SECONDS(1));
		return;
	}

	LOG_INF("TjMax %u C", data->tjmax);
	data->tjmax_valid = true;
	data->cpu_up = true;
}

/* 
 * Utility functions taken directly from samples
 */
static int peci_get_tjmax(const struct device *dev, uint8_t *tjmax)
{
	int ret;
	int retries = 3;
	uint8_t peci_resp;
	uint8_t value;
	struct peci_msg packet;

	uint8_t peci_resp_buf[PECI_RD_PKG_LEN_DWORD+1] = {0};
	uint8_t peci_req_buf[] = { PECI_CONFIGHOSTID,
				PECI_CONFIGINDEX_TJMAX,
				PECI_CONFIGPARAM & 0x00FF,
				(PECI_CONFIGPARAM & 0xFF00) >> 8,
	};

	packet.tx_buffer.buf = peci_req_buf;
	packet.tx_buffer.len = PECI_RD_PKG_WR_LEN;
	packet.rx_buffer.buf = peci_resp_buf;
	packet.rx_buffer.len = PECI_RD_PKG_LEN_DWORD;

	/*
	 * A reply counts only if the transfer succeeded, the read FCS matches,
	 * the completion code is success and the value is in range. Anything
	 * else is retried here, then by peci_ping() a second later; *tjmax is
	 * written only on a good reply.
	 */
	do {
		memset(peci_resp_buf, 0, sizeof(peci_resp_buf));
		packet.addr = PECI_HOST_ADDR;
		packet.cmd_code = PECI_CMD_RD_PKG_CFG0;

		ret = peci_transfer(dev, &packet);
		retries--;

		if (ret == 0 && peci_rx_fcs_ok(&packet)) {
			peci_resp = packet.rx_buffer.buf[0];
			/* Data byte 2 = bits 23:16 of the Temperature Target dword */
			value = packet.rx_buffer.buf[3];

			if (peci_resp != PECI_CC_RSP_SUCCESS) {
				LOG_DBG("TjMax read: completion code 0x%02x", peci_resp);
				ret = -EIO;
			} else if (value < PECI_TJMAX_MIN || value > PECI_TJMAX_MAX) {
				LOG_ERR("TjMax read: %u C out of range", value);
				ret = -ERANGE;
			} else {
				*tjmax = value;
				return 0;
			}
		} else if (ret == 0) {
			ret = -EIO; /* bad FCS */
		}

		k_sleep(K_MSEC(1));
	} while (retries > 0);

	return ret;
}

static int peci_get_temp(const struct device *dev, float *temperature)
{
	const struct peci_dev_config *config = dev->config;
	struct x86_peci_temp_data *data = dev->data;
	int16_t raw_cpu_temp;
	uint16_t raw_reading;
	int32_t milli_c;
	double tmp;
	int ret;
	struct peci_msg packet = {0};

	uint8_t peci_resp_buf[PECI_GET_TEMP_RD_LEN+1];

	data->temp_valid = false;

	if (!data->cpu_up) return -ENODEV;

	packet.tx_buffer.buf = NULL;
	packet.tx_buffer.len = PECI_GET_TEMP_WR_LEN;
	packet.rx_buffer.buf = peci_resp_buf;
	packet.rx_buffer.len = PECI_GET_TEMP_RD_LEN;

	packet.addr = PECI_HOST_ADDR;
	packet.cmd_code = PECI_CMD_GET_TEMP0;

	ret = peci_transfer(config->peci_dev, &packet);
	if (ret) {
		LOG_ERR("PECI get temp failed %d",ret);
		return ret;
	}

	/* Corrupted reply: no value; consumers count it as a failed read */
	if (!peci_rx_fcs_ok(&packet)) {
		return -EBADMSG;
	}

	raw_cpu_temp = (int16_t)(packet.rx_buffer.buf[PECI_GET_TEMP_LSB] |
			(int16_t)((packet.rx_buffer.buf[PECI_GET_TEMP_MSB] << 8) & 0xFF00));
	raw_reading = (uint16_t)raw_cpu_temp;

	/* Error codes are not temperatures: report the safe temperature */
	if (raw_reading >= PECI_GET_TEMP_ERR_FIRST && raw_reading <= PECI_GET_TEMP_ERR_LAST) {
		LOG_ERR("Invalid PECI temp 0x%04x, reporting safe temp %d C",
			raw_reading, PECI_SAFE_TEMP);
		*temperature = PECI_SAFE_TEMP;
		data->temp_valid = true;
		return -EBADMSG;
	}

	/*
	 * 0x0000 is exactly TjMax and a positive value is above it: both are
	 * real readings and are reported as such, so the fans and the BMC see
	 * the CPU at its limit. EC thermal management (which would shut the
	 * system down on such a reading) is not used with this driver, and the
	 * CPU's own throttling and THERMTRIP# still protect it.
	 */
	if (raw_cpu_temp >= 0) {
		if (!data->at_tjmax) {
			LOG_WRN("PECI temp at or above TjMax (raw 0x%04x)", raw_reading);
			data->at_tjmax = true;
		}
	} else {
		data->at_tjmax = false;
	}

	raw_cpu_temp = ~raw_cpu_temp + 1;
	*temperature = (float)(raw_cpu_temp & 0x3F) / 64;
	raw_cpu_temp = (raw_cpu_temp >> 6);
	tmp = (double)(*temperature + raw_cpu_temp);
	tmp = (double)data->tjmax - tmp;
	*temperature = (float)tmp;
	data->temp_valid = true;

	/* No float printf support on this target: print milli-degrees C */
	milli_c = (int32_t)(*temperature * 1000.0f);
	LOG_DBG("PECI CPU temp %s%d.%03d C (raw 0x%04x, TjMax %u C)",
		milli_c < 0 ? "-" : "", abs(milli_c) / 1000, abs(milli_c) % 1000,
		raw_reading, data->tjmax);

	return 0;
}

static int x86_peci_temp_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	struct x86_peci_temp_data *data = dev->data;
	int ret;

	if (chan != SENSOR_CHAN_ALL && chan != SENSOR_CHAN_DIE_TEMP) {
		return -ENOTSUP;
	}
	ret = peci_get_temp(dev, &data->temp_out);

	return ret;
}

static int x86_peci_temp_channel_get(const struct device *dev, enum sensor_channel chan,
				    struct sensor_value *val)
{
	struct x86_peci_temp_data *data = dev->data;

	if (chan != SENSOR_CHAN_ALL && chan != SENSOR_CHAN_DIE_TEMP) {
		return -ENOTSUP;
	}
	if (!data->temp_valid) {
		return -ENODATA;
	}

	return sensor_value_from_float(val, data->temp_out);
}

/* SENSOR_ATTR_UPPER_THRESH reports TjMax, once it has been read (else -ENODATA) */
static int x86_peci_temp_attr_get(const struct device *dev, enum sensor_channel chan,
				  enum sensor_attribute attr, struct sensor_value *val)
{
	struct x86_peci_temp_data *data = dev->data;

	if (chan != SENSOR_CHAN_ALL && chan != SENSOR_CHAN_DIE_TEMP) {
		return -ENOTSUP;
	}
	if (attr != SENSOR_ATTR_UPPER_THRESH) {
		return -ENOTSUP;
	}
	if (!data->tjmax_valid) {
		return -ENODATA;
	}

	val->val1 = data->tjmax;
	val->val2 = 0;

	return 0;
}

static const struct sensor_driver_api x86_peci_temp_driver_api = {
	.sample_fetch = x86_peci_temp_sample_fetch,
	.channel_get = x86_peci_temp_channel_get,
	.attr_get = x86_peci_temp_attr_get,
};

static int x86_peci_temp_init(const struct device *dev)
{
	const struct peci_dev_config *config = dev->config;
	struct x86_peci_temp_data *data = dev->data;
	int ret;

	ret = peci_config(config->peci_dev, 1000u);
	if (ret) {
		LOG_ERR("Failed to configure bitrate");
		return 0;
	}

	peci_enable(config->peci_dev);

	data->dev = dev;
	k_work_init_delayable(&data->peci_check_work, peci_ping);
	k_work_schedule(&data->peci_check_work, K_SECONDS(5));

	return 0;
}

#ifdef CONFIG_PM_DEVICE
/*
 * TURN_OFF/TURN_ON come from the power domain the node sits on (e.g. one that
 * follows host S0). They only gate reads through cpu_up: peci_ping() runs
 * only after EC boot, and TjMax isn't re-read on host power cycles. If the
 * first ping hasn't succeeded yet, it is left to set cpu_up itself.
 */
static int x86_peci_temp_pm_action(const struct device *dev,
				   enum pm_device_action action)
{
	struct x86_peci_temp_data *data = dev->data;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
	case PM_DEVICE_ACTION_RESUME:
		/* No state to save: the bus is idle between transfers */
		break;
	case PM_DEVICE_ACTION_TURN_OFF:
		data->cpu_up = false;
		break;
	case PM_DEVICE_ACTION_TURN_ON:
		data->cpu_up = data->tjmax_valid;
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}
#endif /* CONFIG_PM_DEVICE */

#define X86_PECI_TEMP_DEFINE(inst)								\
	static struct x86_peci_temp_data x86_peci_temp_dev_data_##inst;				\
												\
	static const struct peci_dev_config peci_dev_config_##inst = {				\
		.peci_dev = DEVICE_DT_GET(DT_PHANDLE(DT_DRV_INST(inst), peci_dev)),		\
	};											\
												\
	PM_DEVICE_DT_INST_DEFINE(inst, x86_peci_temp_pm_action);				\
												\
	SENSOR_DEVICE_DT_INST_DEFINE(inst, x86_peci_temp_init, PM_DEVICE_DT_INST_GET(inst),	\
			      &x86_peci_temp_dev_data_##inst, &peci_dev_config_##inst,		\
			      POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY,				\
			      &x86_peci_temp_driver_api);					\

DT_INST_FOREACH_STATUS_OKAY(X86_PECI_TEMP_DEFINE)
