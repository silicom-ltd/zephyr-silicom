/**
 * @file
 *
 * @brief Public APIs for the I2C LM75 Temp Target driver.
 */

/*
 * Copyright (c) 2026 Silicom Connectivity Solutions, Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_DRIVERS_I2C_TARGET_LM75_H_
#define ZEPHYR_INCLUDE_DRIVERS_I2C_TARGET_LM75_H_

#include <stdbool.h>
#include <zephyr/device.h>

/**
 * @brief I2C LM75 Target Driver API
 * @defgroup i2c_lm75_target_api I2C LM75 Target Driver API
 * @ingroup io_interfaces
 * @{
 */

/**
 * @brief Program memory of the virtual EEPROM
 *
 * @param dev Pointer to the device structure for the driver instance.
 * @param eeprom_data Pointer of data to program into the virtual eeprom memory
 * @param length Length of data to program into the virtual eeprom memory
 *
 * @retval 0 If successful.
 * @retval -EINVAL Invalid data size
 */
int eeprom_target_program(const struct device *dev, const uint8_t *eeprom_data,
			 unsigned int length);

/**
 * @brief Read single byte of virtual EEPROM memory
 *
 * @param dev Pointer to the device structure for the driver instance.
 * @param eeprom_data Pointer of byte where to store the virtual eeprom memory
 * @param offset Offset into EEPROM memory where to read the byte
 *
 * @retval 0 If successful.
 * @retval -EINVAL Invalid data pointer or offset
 */
int eeprom_target_read(const struct device *dev, uint8_t *eeprom_data,
		      unsigned int offset);

/**
 * @brief Change the address of eeprom taget at runtime
 *
 * @param dev Pointer to the device structure for the driver instance.
 * @param addr New address to assign to the eeprom target devide
 *
 * @retval 0 Is successful
 * @retval -EINVAL If parameters are invalid
 * @retval -EIO General input / output error during i2c_taget_register
 * @retval -ENOSYS If target mode is not implemented
 */
int eeprom_target_set_addr(const struct device *dev, uint8_t addr);

/**
 * @brief Whether the LM75 target is serving a real reading
 *
 * True when the latest poll (every 500 ms) read the backing target-sensor
 * successfully. False before the first successful poll, and while the device
 * is powered off. Also false after any failed poll, whatever is served for
 * it: the last good reading (up to 3 failures in a row), 72 deg C (from the
 * 4th failure in a row until a read succeeds), or the sensor's own safe
 * value (-EBADMSG). See failsafe-temp-millic in lm75-base.yaml for what is
 * served in each case.
 *
 * @param dev Pointer to the device structure for the driver instance.
 */
bool lm75_target_sensor_valid(const struct device *dev);

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_DRIVERS_I2C_TARGET_LM75_H_ */
