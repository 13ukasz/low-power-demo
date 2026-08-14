#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/logging/log.h>

#include "bme280.h"
#include "sensor_manager.h"
#include "storage/data_store.h"

LOG_MODULE_REGISTER(bme280_sensor, LOG_LEVEL_INF);

static const struct device *bme280_dev;
static K_SEM_DEFINE(env_start_sem, 0, 1);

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

		while (sensor_manager_is_running()) {
			struct capture_config cfg;

			sensor_manager_get_config(&cfg);
			uint16_t interval_s = cfg.env_interval_s;
			uint8_t  mask       = cfg.sensor_mask;

			if (interval_s == 0) {
				k_msleep(1000);
				continue;
			}

			k_sleep(K_SECONDS(interval_s));

			if (!sensor_manager_is_running()) {
				break;
			}

			if (!device_is_ready(bme280_dev)) {
				continue;
			}

			int rc = sensor_sample_fetch(bme280_dev);
			if (rc) {
				LOG_WRN("BME280 fetch err %d", rc);
				continue;
			}

			struct sensor_value sv_temp = {0}, sv_press = {0}, sv_hum = {0};

			if (mask & SENSOR_MASK_TEMP) {
				sensor_channel_get(bme280_dev, SENSOR_CHAN_AMBIENT_TEMP, &sv_temp);
			}
			if (mask & SENSOR_MASK_PRESS) {
				sensor_channel_get(bme280_dev, SENSOR_CHAN_PRESS, &sv_press);
			}
			if (mask & SENSOR_MASK_HUM) {
				sensor_channel_get(bme280_dev, SENSOR_CHAN_HUMIDITY, &sv_hum);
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

int bme280_sensor_init(void)
{
	bme280_dev = DEVICE_DT_GET_ONE(bosch_bme280);
	if (!device_is_ready(bme280_dev)) {
		LOG_ERR("BME280 not ready");
		bme280_dev = NULL;
	} else {
		LOG_INF("BME280 ready");
	}

	k_thread_create(&env_thread, env_stack, ENV_STACK_SIZE,
			env_thread_fn, NULL, NULL, NULL,
			ENV_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&env_thread, "env");

	return 0;
}

void bme280_sensor_start(void)
{
	if (bme280_dev) {
		/* Resume (cascades to the i2c_vdd power domain if this is
		 * the first claim) before the sampling thread's first fetch -
		 * bme280_sample_fetch_helper() refuses to fetch while the
		 * driver reports itself suspended. */
		pm_device_runtime_get(bme280_dev);
		k_sem_give(&env_start_sem);
	}
}

void bme280_sensor_stop(void)
{
	if (bme280_dev) {
		pm_device_runtime_put(bme280_dev);
	}
}
