#pragma once

#include <stdint.h>
#include <stdbool.h>

/*
 * sensor_mask bits — controls which channels are captured and transferred.
 * When imu_hz > 0 the BMI270 is sampled; bits 0/1 filter what goes into storage.
 * When env_interval_s > 0 the BME680 is sampled; bits 2-5 filter channels.
 */
#define SENSOR_MASK_ACCEL   BIT(0)
#define SENSOR_MASK_GYRO    BIT(1)
#define SENSOR_MASK_TEMP    BIT(2)
#define SENSOR_MASK_PRESS   BIT(3)
#define SENSOR_MASK_HUM     BIT(4)
#define SENSOR_MASK_IMU     (SENSOR_MASK_ACCEL | SENSOR_MASK_GYRO)
#define SENSOR_MASK_ENV     (SENSOR_MASK_TEMP | SENSOR_MASK_PRESS | SENSOR_MASK_HUM)
#define SENSOR_MASK_ALL     (SENSOR_MASK_IMU | SENSOR_MASK_ENV)

struct capture_config {
	uint8_t  sensor_mask;       /* SENSOR_MASK_* bitmask           */
	uint16_t imu_hz;            /* BMI270 ODR in Hz; 0 = disabled  */
	uint16_t env_interval_s;    /* BME680 interval in s; 0 = disabled */
};

/* Default: 100 Hz IMU, 10 s ENV, all channels */
#define CAPTURE_CONFIG_DEFAULT \
	{ .sensor_mask = SENSOR_MASK_ALL, .imu_hz = 100U, .env_interval_s = 10U }

int  sensor_manager_init(void);
void sensor_manager_configure(const struct capture_config *cfg);
void sensor_manager_start(void);
void sensor_manager_stop(void);
bool sensor_manager_is_running(void);

/* Current active config (copy) */
void sensor_manager_get_config(struct capture_config *out);
