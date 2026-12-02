/*
 * Copyright (c) 2026 Silicom Connectivity Solutions, Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_i2c_target_lm75

#include <zephyr/sys/util.h>
#include <zephyr/kernel.h>
#include <errno.h>
#include <zephyr/drivers/i2c.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/i2c/target/lm75.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/atomic.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(lm75_target, CONFIG_I2C_LM75_TARGET_LOG_LEVEL);

/*
 * After this many consecutive transient read failures, stop serving the
 * last good reading and serve LM75_TARGET_STALE_MILLIC instead, so the fans
 * don't follow an old temperature. 4 matches the PECI bus driver, which
 * does a full bus reset on the 4th consecutive timeout.
 */
#define LM75_TARGET_MAX_FAILS		4

/*
 * Mirrors the safe temperature x86_peci_temp reports for an invalid PECI
 * reply (PECI_SAFE_TEMP), so a sensor that keeps failing drives the fans
 * the same way as a CPU that answers with an error.
 */
#define LM75_TARGET_STALE_MILLIC	72000

struct i2c_lm75_target_data {
	struct i2c_target_config config;
	const struct device *dev;
	struct k_work_delayable sensor_work;
	uint32_t reg_ptr;
	uint8_t lm75_regs[8];
	bool msb;
	bool write_reg;
	/* Latest poll read target_sensor successfully (see lm75_target_sensor_valid()) */
	atomic_t sensor_valid;
	/*
	 * Latest successful reading, served when a poll fails with a
	 * transient error; have_last_good is cleared on TURN_OFF.
	 */
	struct sensor_value last_good;
	atomic_t have_last_good;
	/* Cleared on TURN_OFF: a poll still running then discards its result */
	atomic_t polling;
	/* Consecutive transient read failures; touched only by the poll and PM */
	uint8_t fail_count;
};

struct i2c_lm75_target_config {
	struct i2c_dt_spec bus;
	const struct device *temp_sensor;
	int32_t failsafe_millic;
};

/* Converts the failsafe-temp-millic devicetree value to a sensor_value. */
static struct sensor_value lm75_target_failsafe_value(int32_t failsafe_millic)
{
	return (struct sensor_value){
		.val1 = failsafe_millic / 1000,
		.val2 = (failsafe_millic % 1000) * 1000,
	};
}

/*
 * Packs a sensor_value temperature into the LM75 register pair
 * (lm75_regs[0]/[1]), shared by the real sensor-sample path and the PM
 * failsafe path below.
 */
static void lm75_target_encode_temp(struct i2c_lm75_target_data *data,
				     const struct sensor_value *temp)
{
	/*
	 * The 12-bit register is a single two's-complement value with an LSB
	 * of 0.0625C (datasheet Table 7-1): Byte 1 holds the integer part,
	 * Byte 2 holds the fractional part (0-15 sixteenths) in its upper
	 * nibble, lower nibble always 0. sensor_value instead splits
	 * val1/val2 by truncating toward zero with matching signs (e.g. -1.5
	 * is val1=-1, val2=-500000), so a negative value with a nonzero
	 * fraction needs the integer part floored by one and the fraction
	 * taken as the distance up from that floor, to match the register's
	 * combined two's-complement meaning.
	 */
	if (temp->val2 == 0) {
		data->lm75_regs[0] = temp->val1;
		data->lm75_regs[1] = 0;
	} else if (temp->val2 > 0) {
		data->lm75_regs[0] = temp->val1;
		data->lm75_regs[1] = (temp->val2 / 62500) << 4;
	} else {
		data->lm75_regs[0] = temp->val1 - 1;
		data->lm75_regs[1] = ((1000000 + temp->val2) / 62500) << 4;
	}

	/* Decode the register pair back (1/16 C steps) to show what the host reads */
	int16_t sixteenths = (int16_t)(((uint16_t)data->lm75_regs[0] << 8) |
				      data->lm75_regs[1]) >> 4;
	int32_t milli_c = (sixteenths * 1000) / 16;

	LOG_DBG("lm75 regs 0x%02x 0x%02x -> %s%d.%04d C",
		data->lm75_regs[0], data->lm75_regs[1], milli_c < 0 ? "-" : "",
		abs(milli_c) / 1000, (abs(sixteenths) % 16) * 625);
}

/*
 * Runs in the system workqueue thread, not ISR context (unlike the k_timer
 * expiry function this replaces). Reschedules itself every 500ms to keep
 * polling the backing sensor while polling is enabled (from init until
 * TURN_OFF, and again from TURN_ON).
 */
static void get_target_sensor_temp(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct i2c_lm75_target_data *data =
		CONTAINER_OF(dwork, struct i2c_lm75_target_data, sensor_work);
	const struct i2c_lm75_target_config *config = data->dev->config;
	struct sensor_value temp;
	const char *note = "";
	int ret;

	ret = sensor_sample_fetch_chan(config->temp_sensor, SENSOR_CHAN_DIE_TEMP);
	if (ret == 0) {
		ret = sensor_channel_get(config->temp_sensor, SENSOR_CHAN_DIE_TEMP, &temp);
	}

	/*
	 * TURN_OFF can arrive while this poll is running (it cancels only a
	 * pending poll, not one in progress): it has already served the
	 * failsafe value, so drop this result and do not re-arm.
	 */
	if (!atomic_get(&data->polling)) {
		return;
	}

	/*
	 * What to serve when there is no reading this poll (documented with
	 * failsafe-temp-millic in lm75-base.yaml):
	 *  -ENODEV:  target_sensor is not ready (e.g. x86_peci_temp before the
	 *            CPU is up): serve failsafe-temp-millic.
	 *  -EBADMSG: target_sensor's reply was not a usable reading; if it
	 *            still provides a value through channel_get (x86_peci_temp:
	 *            its safe temperature on a 0x8000-0x81FF reply), serve that
	 *            value. Otherwise (x86_peci_temp: bad FCS) handle it as
	 *            below.
	 *  other:    transient failure while target_sensor should be readable
	 *            (e.g. a PECI transfer error): keep serving the last good
	 *            reading, or failsafe-temp-millic if there is none yet.
	 *            From the LM75_TARGET_MAX_FAILS-th failure in a row, serve
	 *            LM75_TARGET_STALE_MILLIC until a read succeeds.
	 */
	if (ret == 0) {
		data->fail_count = 0;
		data->last_good = temp;
		atomic_set(&data->have_last_good, 1);
	} else if (ret == -EBADMSG &&
		   sensor_channel_get(config->temp_sensor, SENSOR_CHAN_DIE_TEMP, &temp) == 0) {
		data->fail_count = 0;
		note = " (sensor error, sensor's safe value)";
	} else if (ret != -ENODEV &&
		   ++data->fail_count >= LM75_TARGET_MAX_FAILS) {
		data->fail_count = LM75_TARGET_MAX_FAILS; /* don't wrap */
		temp = lm75_target_failsafe_value(LM75_TARGET_STALE_MILLIC);
		note = " (read failed repeatedly, stale value)";
	} else if (ret != -ENODEV && atomic_get(&data->have_last_good)) {
		temp = data->last_good;
		note = " (read failed, last good reading)";
	} else {
		if (ret == -ENODEV) {
			data->fail_count = 0;
		}
		temp = lm75_target_failsafe_value(config->failsafe_millic);
		note = (ret == -ENODEV) ? " (sensor not ready, failsafe)" :
					  " (read failed, no reading yet, failsafe)";
	}

	lm75_target_encode_temp(data, &temp);
	/* Only a real reading counts as valid (silicom,fan-reset-hold waits on it) */
	atomic_set(&data->sensor_valid, ret == 0);

	/* val2 is millionths: zero-pad it, and print the sign once */
	LOG_DBG("lm75 target sensor read %s%d.%06d%s ret=%d",
		(temp.val1 < 0 || temp.val2 < 0) ? "-" : "",
		abs(temp.val1), abs(temp.val2), note, ret);

	k_work_reschedule(dwork, K_MSEC(500));
}

static int lm75_target_write_requested(struct i2c_target_config *config)
{
	struct i2c_lm75_target_data *data = CONTAINER_OF(config,
						struct i2c_lm75_target_data,
						config);

	data->write_reg = true;

	return 0;
}

static int lm75_target_read_requested(struct i2c_target_config *config,
				       uint8_t *val)
{
	struct i2c_lm75_target_data *data = CONTAINER_OF(config,
						struct i2c_lm75_target_data,
						config);

	/*
	 * Called once per transaction, at a fresh START (repeated or not),
	 * to supply the *first* byte -- never mid-stream (see i2c.h). Always
	 * start at the MSB rather than branching on data->msb, which can be
	 * left stale (false) by a prior transaction that stopped after an
	 * odd number of bytes, e.g. a master that reads only the MSB of a
	 * 2-byte register (explicitly valid per the LM75/DS75LV datasheets)
	 * or a 1-byte Configuration register read -- otherwise the next
	 * independent read transaction would hand back the LSB first.
	 */
	*val = data->lm75_regs[data->reg_ptr*2];
	data->msb = false;

	return 0;
}

static int lm75_target_write_received(struct i2c_target_config *config,
				       uint8_t val)
{
	struct i2c_lm75_target_data *data = CONTAINER_OF(config,
						struct i2c_lm75_target_data,
						config);

	/* In case EEPROM wants to be R/O, return !0 here could trigger
	 * a NACK to the I2C controller, support depends on the
	 * I2C controller support
	 */
	if (data->write_reg) {
		/* Two pointer bits (4 registers), as on a real LM75 */
		data->reg_ptr = val & 0x03;
		/*
		 * Always resync to the MSB slot here, regardless of which
		 * register this points to (including Configuration, a
		 * single-byte register): otherwise a stale data->msb left
		 * over from an odd-byte-count prior transaction would land
		 * the first data byte of this one in the wrong slot too.
		 */
		data->msb = true;
		data->write_reg = false;
	} else if (data->reg_ptr == 0) {
		return 0;
	} else if (data->msb) {
		data->msb = false;
		data->lm75_regs[data->reg_ptr*2] = val;
	} else {
		data->msb = true;
		data->lm75_regs[data->reg_ptr*2+1] = val;
	}

	return 0;
}

static int lm75_target_read_processed(struct i2c_target_config *config,
				       uint8_t *val)
{
	struct i2c_lm75_target_data *data = CONTAINER_OF(config,
						struct i2c_lm75_target_data,
						config);
	if (data->msb) {
		*val = data->lm75_regs[data->reg_ptr*2];
		data->msb = false;
	} else {
		*val = data->lm75_regs[data->reg_ptr*2+1];
		data->msb = true;
	}

	/* Increment will be done in the next read_processed callback
	 * In case of STOP, the byte won't be taken in account
	 */

	return 0;
}

static int lm75_target_stop(struct i2c_target_config *config)
{
	struct i2c_lm75_target_data *data = CONTAINER_OF(config,
						struct i2c_lm75_target_data,
						config);

	data->write_reg = false;

	return 0;
}

static int lm75_target_register(const struct device *dev)
{
	const struct i2c_lm75_target_config *cfg = dev->config;
	struct i2c_lm75_target_data *data = dev->data;

	return i2c_target_register(cfg->bus.bus, &data->config);
}

static int lm75_target_unregister(const struct device *dev)
{
	const struct i2c_lm75_target_config *cfg = dev->config;
	struct i2c_lm75_target_data *data = dev->data;

	return i2c_target_unregister(cfg->bus.bus, &data->config);
}

static const struct i2c_target_driver_api api_funcs = {
	.driver_register = lm75_target_register,
	.driver_unregister = lm75_target_unregister,
};

static const struct i2c_target_callbacks lm75_callbacks = {
	.write_requested = lm75_target_write_requested,
	.read_requested = lm75_target_read_requested,
	.write_received = lm75_target_write_received,
	.read_processed = lm75_target_read_processed,
	.stop = lm75_target_stop,
};

static int i2c_lm75_target_init(const struct device *dev)
{
	struct i2c_lm75_target_data *data = dev->data;
	const struct i2c_lm75_target_config *cfg = dev->config;
	struct sensor_value failsafe;

	if (!device_is_ready(cfg->bus.bus)) {
		LOG_ERR("I2C controller device not ready");
		return -ENODEV;
	}

	data->reg_ptr = 0;
	data->write_reg = false;

	/*
	 * Seed the temperature register pair with the failsafe value, not an
	 * arbitrary pattern, so a read before the first real sensor sample
	 * completes (500ms after init) can't return a bogus/zero-ish reading.
	 */
	failsafe = lm75_target_failsafe_value(cfg->failsafe_millic);
	lm75_target_encode_temp(data, &failsafe);

	data->lm75_regs[2] = 0x33;
	data->lm75_regs[3] = 0x44;
	data->lm75_regs[4] = 0x55;
	data->lm75_regs[5] = 0x66;
	data->lm75_regs[6] = 0x77;
	data->lm75_regs[7] = 0x88;
	data->config.address = cfg->bus.addr;
	data->config.callbacks = &lm75_callbacks;

	if (lm75_target_register(dev) < 0) {
		LOG_ERR(" register failed");
	}

	data->dev = dev;
	k_work_init_delayable(&data->sensor_work, get_target_sensor_temp);
	atomic_set(&data->polling, 1);
	k_work_schedule(&data->sensor_work, K_MSEC(500));

	return 0;
}

bool lm75_target_sensor_valid(const struct device *dev)
{
	struct i2c_lm75_target_data *data = dev->data;

	return atomic_get(&data->sensor_valid) != 0;
}

#ifdef CONFIG_PM_DEVICE
/*
 * TURN_OFF/TURN_ON come from the power domain this node sits on: the
 * backing target_sensor loses power along with it, so stop polling it
 * while off and resume once power is back. TURN_OFF cancels a pending poll
 * without waiting; a poll already running finishes its fetch, then sees
 * polling cleared, discards the result and does not re-arm.
 */
static int lm75_target_pm_action(const struct device *dev,
				  enum pm_device_action action)
{
	const struct i2c_lm75_target_config *config = dev->config;
	struct i2c_lm75_target_data *data = dev->data;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
	case PM_DEVICE_ACTION_RESUME:
		/* No state to save: polling just re-reads the latest sample */
		break;
	case PM_DEVICE_ACTION_TURN_OFF: {
		struct sensor_value failsafe = lm75_target_failsafe_value(config->failsafe_millic);

		atomic_set(&data->polling, 0);
		k_work_cancel_delayable(&data->sensor_work);
		atomic_set(&data->sensor_valid, 0);
		data->fail_count = 0;
		/* The last reading predates the power loss: never serve it again */
		atomic_set(&data->have_last_good, 0);
		/*
		 * target_sensor loses power along with this node, so its last
		 * sample is stale; report the configured failsafe value
		 * instead of continuing to serve it until power returns.
		 */
		lm75_target_encode_temp(data, &failsafe);
		break;
	}
	case PM_DEVICE_ACTION_TURN_ON:
		atomic_set(&data->polling, 1);
		k_work_reschedule(&data->sensor_work, K_MSEC(500));
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}
#endif /* CONFIG_PM_DEVICE */

#define I2C_LM75_INIT(inst)						\
	static struct i2c_lm75_target_data				\
		i2c_lm75_target_##inst##_dev_data;			\
									\
	static const struct i2c_lm75_target_config			\
		i2c_lm75_target_##inst##_cfg = {			\
		.bus = I2C_DT_SPEC_INST_GET(inst),			\
		.temp_sensor = DEVICE_DT_GET(DT_PHANDLE(DT_DRV_INST(inst), target_sensor)),  \
		.failsafe_millic = DT_INST_PROP(inst, failsafe_temp_millic),	\
	};								\
									\
	PM_DEVICE_DT_INST_DEFINE(inst, lm75_target_pm_action);		\
									\
	DEVICE_DT_INST_DEFINE(inst,					\
			    &i2c_lm75_target_init,			\
			    PM_DEVICE_DT_INST_GET(inst),		\
			    &i2c_lm75_target_##inst##_dev_data,		\
			    &i2c_lm75_target_##inst##_cfg,		\
			    POST_KERNEL,				\
			    CONFIG_LM75_TARGET_INIT_PRIORITY,		\
			    &api_funcs);

DT_INST_FOREACH_STATUS_OKAY(I2C_LM75_INIT)
