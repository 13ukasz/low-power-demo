#pragma once

/* Initializes the BME280 and starts its (initially blocked) capture thread. */
int bme280_sensor_init(void);

/* Unblocks the capture thread; no-op if the device isn't ready. */
void bme280_sensor_start(void);
