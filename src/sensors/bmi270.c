#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/logging/log.h>

#include "bmi270.h"
#include "sensor_manager.h"
#include "storage/data_store.h"

LOG_MODULE_REGISTER(bmi270_sensor, LOG_LEVEL_INF);

static const struct device *bmi270_dev;
static K_SEM_DEFINE(imu_start_sem, 0, 1);

static int16_t sv_to_mm_s2(const struct sensor_value *sv)
{
	/* m/s² → mm/s²,  clamped to int16 */
	int32_t v = sv->val1 * 1000 + sv->val2 / 1000;

	if (v > INT16_MAX) {
		return INT16_MAX;
	}
	if (v < INT16_MIN) {
		return INT16_MIN;
	}
	return (int16_t)v;
}

static int16_t sv_to_mrad_s(const struct sensor_value *sv)
{
	/* rad/s → mrad/s, clamped to int16 */
	int32_t v = sv->val1 * 1000 + sv->val2 / 1000;

	if (v > INT16_MAX) {
		return INT16_MAX;
	}
	if (v < INT16_MIN) {
		return INT16_MIN;
	}
	return (int16_t)v;
}

void bmi270_sensor_set_odr(uint16_t hz)
{
	if (!bmi270_dev) {
		return;
	}

	struct sensor_value odr = { .val1 = hz, .val2 = 0 };

	/* Set accel ODR — also controls power mode (≥100Hz = performance) */
	sensor_attr_set(bmi270_dev, SENSOR_CHAN_ACCEL_XYZ,
			SENSOR_ATTR_SAMPLING_FREQUENCY, &odr);
	/* Set gyro ODR (min supported: 25Hz; driver maps lower values up) */
	sensor_attr_set(bmi270_dev, SENSOR_CHAN_GYRO_XYZ,
			SENSOR_ATTR_SAMPLING_FREQUENCY, &odr);

	LOG_INF("BMI270 ODR set to %u Hz", hz);
}

#define IMU_STACK_SIZE  1024
#define IMU_PRIORITY    2

K_THREAD_STACK_DEFINE(imu_stack, IMU_STACK_SIZE);
static struct k_thread imu_thread;

static void imu_thread_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	while (1) {
		/* Wait for capture to start */
		k_sem_take(&imu_start_sem, K_FOREVER);
		LOG_INF("IMU capture started");

		while (sensor_manager_is_running()) {
			struct capture_config cfg;

			sensor_manager_get_config(&cfg);
			uint16_t hz   = cfg.imu_hz;
			uint8_t  mask = cfg.sensor_mask;

			if (hz == 0) {
				k_msleep(100);
				continue;
			}

			uint32_t period_ms = 1000U / hz;

			k_msleep(period_ms);

			if (!device_is_ready(bmi270_dev)) {
				continue;
			}

			int rc = sensor_sample_fetch(bmi270_dev);
			if (rc) {
				LOG_WRN("BMI270 fetch err %d", rc);
				continue;
			}

			struct sensor_value acc[3] = {0};
			struct sensor_value gyr[3] = {0};

			if (mask & SENSOR_MASK_ACCEL) {
				sensor_channel_get(bmi270_dev, SENSOR_CHAN_ACCEL_XYZ, acc);
			}
			if (mask & SENSOR_MASK_GYRO) {
				sensor_channel_get(bmi270_dev, SENSOR_CHAN_GYRO_XYZ, gyr);
			}

			struct imu_sample s = {
				.ts_ms = k_uptime_get_32(),
				.ax = sv_to_mm_s2(&acc[0]),
				.ay = sv_to_mm_s2(&acc[1]),
				.az = sv_to_mm_s2(&acc[2]),
				.gx = sv_to_mrad_s(&gyr[0]),
				.gy = sv_to_mrad_s(&gyr[1]),
				.gz = sv_to_mrad_s(&gyr[2]),
			};

			data_store_imu_push(&s);
		}

		LOG_INF("IMU capture stopped");
	}
}

int bmi270_sensor_init(void)
{
	bmi270_dev = DEVICE_DT_GET_ONE(bosch_bmi270);
	if (!device_is_ready(bmi270_dev)) {
		LOG_ERR("BMI270 not ready");
		bmi270_dev = NULL;
	} else {
		LOG_INF("BMI270 ready");
		/* Configure initial scale: 4G accel, 500dps gyro */
		struct sensor_value scale;

		scale.val1 = 4;
		scale.val2 = 0;
		sensor_attr_set(bmi270_dev, SENSOR_CHAN_ACCEL_XYZ,
				SENSOR_ATTR_FULL_SCALE, &scale);

		scale.val1 = 500;
		sensor_attr_set(bmi270_dev, SENSOR_CHAN_GYRO_XYZ,
				SENSOR_ATTR_FULL_SCALE, &scale);
	}

	k_thread_create(&imu_thread, imu_stack, IMU_STACK_SIZE,
			imu_thread_fn, NULL, NULL, NULL,
			IMU_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&imu_thread, "imu");

	return 0;
}

void bmi270_sensor_start(void)
{
	if (bmi270_dev) {
		k_sem_give(&imu_start_sem);
	}
}
