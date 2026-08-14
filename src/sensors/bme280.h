#pragma once

/* Initializes the BME280 and starts its (initially blocked) capture thread. */
int bme280_sensor_init(void);

/* Resumes the device (pm_device_runtime_get) and unblocks the capture
 * thread. No-op if the device isn't ready. */
void bme280_sensor_start(void);

/* Releases the device (pm_device_runtime_put) - the driver's own PM_DEVICE
 * action puts it to sleep. Must only be called after a matching
 * bme280_sensor_start(). */
void bme280_sensor_stop(void);
