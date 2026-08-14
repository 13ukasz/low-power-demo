#pragma once

#include <stdint.h>

/* Initializes the BMI270 and starts its (initially blocked) capture thread. */
int bmi270_sensor_init(void);

void bmi270_sensor_set_odr(uint16_t hz);

/* Resumes the device (pm_device_runtime_get), applies hz, unblocks the
 * capture thread. No-op if the device isn't ready. */
void bmi270_sensor_start(uint16_t hz);

/* Releases the device (pm_device_runtime_put) - suspends accel/gyro via
 * the driver's own PM_DEVICE action. Must only be called after a matching
 * bmi270_sensor_start(). */
void bmi270_sensor_stop(void);

/* Arms continuous low-ODR any-motion detection + logs on INT1 fire.
 * No-op if CONFIG_BMI270_TRIGGER isn't enabled. Must be called after the
 * i2c_vdd domain has runtime PM enabled (i.e. after sensor_manager_init()'s
 * pm_device_runtime_enable() call on it) - see the long comment at its
 * definition in bmi270.c for why. */
void bmi270_sensor_arm_motion_wake(void);
