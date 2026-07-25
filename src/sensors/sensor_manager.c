#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/logging/log.h>

#include "sensor_manager.h"
#include "storage/data_store.h"

LOG_MODULE_REGISTER(sensor_mgr, LOG_LEVEL_INF);

/* ── Devices ─────────────────────────────────────────────────── */
static const struct device *bmi270_dev;
static const struct device *bme680_dev;

/* ── State ───────────────────────────────────────────────────── */
static volatile bool          capture_running;
static struct capture_config  active_cfg = CAPTURE_CONFIG_DEFAULT;
static K_MUTEX_DEFINE(cfg_mutex);

/* Semaphores: given when capture_running flips to true */
static K_SEM_DEFINE(imu_start_sem, 0, 1);
static K_SEM_DEFINE(env_start_sem, 0, 1);

/* ── Sensor value helpers ────────────────────────────────────── */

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

/* ── BMI270 ODR configuration ────────────────────────────────── */

static void bmi270_set_odr(uint16_t hz)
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

/* ── IMU thread ──────────────────────────────────────────────── */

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

		while (capture_running) {
			k_mutex_lock(&cfg_mutex, K_FOREVER);
			uint16_t hz   = active_cfg.imu_hz;
			uint8_t  mask = active_cfg.sensor_mask;
			k_mutex_unlock(&cfg_mutex);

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

/* ── ENV thread ──────────────────────────────────────────────── */

#define ENV_STACK_SIZE  1024
#define ENV_PRIORITY    5

K_THREAD_STACK_DEFINE(env_stack, ENV_STACK_SIZE);
static struct k_thread env_thread;

static void env_thread_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	while (1) {
		k_sem_take(&env_start_sem, K_FOREVER);
		LOG_INF("ENV capture started");

		while (capture_running) {
			k_mutex_lock(&cfg_mutex, K_FOREVER);
			uint16_t interval_s = active_cfg.env_interval_s;
			uint8_t  mask       = active_cfg.sensor_mask;
			k_mutex_unlock(&cfg_mutex);

			if (interval_s == 0) {
				k_msleep(1000);
				continue;
			}

			k_sleep(K_SECONDS(interval_s));

			if (!capture_running) {
				break;
			}

			if (!device_is_ready(bme680_dev)) {
				continue;
			}

			int rc = sensor_sample_fetch(bme680_dev);
			if (rc) {
				LOG_WRN("BME680 fetch err %d", rc);
				continue;
			}

			struct sensor_value sv_temp = {0}, sv_press = {0}, sv_hum = {0};

			if (mask & SENSOR_MASK_TEMP) {
				sensor_channel_get(bme680_dev, SENSOR_CHAN_AMBIENT_TEMP, &sv_temp);
			}
			if (mask & SENSOR_MASK_PRESS) {
				sensor_channel_get(bme680_dev, SENSOR_CHAN_PRESS, &sv_press);
			}
			if (mask & SENSOR_MASK_HUM) {
				sensor_channel_get(bme680_dev, SENSOR_CHAN_HUMIDITY, &sv_hum);
			}

			/* Pressure: val1 in kPa → convert to Pa */
			struct env_sample s = {
				.ts_ms        = k_uptime_get_32(),
				.temp_m_deg_c = sv_temp.val1 * 1000 + sv_temp.val2 / 1000,
				.press_pa     = (uint32_t)(sv_press.val1 * 1000
						+ sv_press.val2 / 1000),
				.hum_m_pct    = (uint32_t)(sv_hum.val1 * 1000
						+ sv_hum.val2 / 1000),
			};

			int ret = data_store_env_push(&s);
			if (ret) {
				LOG_WRN("ENV push failed (%d)", ret);
			} else {
				LOG_DBG("ENV: T=%d.%03d°C P=%uPa H=%u.%03d%%",
					s.temp_m_deg_c / 1000, abs(s.temp_m_deg_c % 1000),
					s.press_pa,
					s.hum_m_pct / 1000, s.hum_m_pct % 1000);
			}
		}

		LOG_INF("ENV capture stopped");
	}
}

/* ── Public API ──────────────────────────────────────────────── */

int sensor_manager_init(void)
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

		bmi270_set_odr(active_cfg.imu_hz);
	}

	bme680_dev = DEVICE_DT_GET_ONE(bosch_bme280);
	if (!device_is_ready(bme680_dev)) {
		LOG_ERR("BME280 not ready");
		bme680_dev = NULL;
	} else {
		LOG_INF("BME280 ready");
	}

	k_thread_create(&imu_thread, imu_stack, IMU_STACK_SIZE,
			imu_thread_fn, NULL, NULL, NULL,
			IMU_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&imu_thread, "imu");

	k_thread_create(&env_thread, env_stack, ENV_STACK_SIZE,
			env_thread_fn, NULL, NULL, NULL,
			ENV_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&env_thread, "env");

	return 0;
}

void sensor_manager_configure(const struct capture_config *cfg)
{
	k_mutex_lock(&cfg_mutex, K_FOREVER);
	active_cfg = *cfg;
	k_mutex_unlock(&cfg_mutex);

	if (bmi270_dev && cfg->imu_hz > 0) {
		bmi270_set_odr(cfg->imu_hz);
	}

	LOG_INF("Config: mask=0x%02X imu=%uHz env=%us",
		cfg->sensor_mask, cfg->imu_hz, cfg->env_interval_s);
}

void sensor_manager_start(void)
{
	if (capture_running) {
		return;
	}
	capture_running = true;

	k_mutex_lock(&cfg_mutex, K_FOREVER);
	uint16_t imu_hz      = active_cfg.imu_hz;
	uint16_t env_int_s   = active_cfg.env_interval_s;
	k_mutex_unlock(&cfg_mutex);

	if (imu_hz > 0 && bmi270_dev) {
		k_sem_give(&imu_start_sem);
	}
	if (env_int_s > 0 && bme680_dev) {
		k_sem_give(&env_start_sem);
	}

	LOG_INF("Capture started");
}

void sensor_manager_stop(void)
{
	capture_running = false;
	LOG_INF("Capture stop requested");
}

bool sensor_manager_is_running(void)
{
	return capture_running;
}

void sensor_manager_get_config(struct capture_config *out)
{
	k_mutex_lock(&cfg_mutex, K_FOREVER);
	*out = active_cfg;
	k_mutex_unlock(&cfg_mutex);
}
