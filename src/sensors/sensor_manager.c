#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "sensor_manager.h"
#include "bmi270.h"
#include "bme280.h"

LOG_MODULE_REGISTER(sensor_mgr, LOG_LEVEL_INF);

/* ── Shared state ────────────────────────────────────────────── */
static volatile bool          capture_running;
static struct capture_config  active_cfg = CAPTURE_CONFIG_DEFAULT;
static K_MUTEX_DEFINE(cfg_mutex);

/* ── Public API ──────────────────────────────────────────────── */

int sensor_manager_init(void)
{
	bmi270_sensor_init();
	bme280_sensor_init();

	bmi270_sensor_set_odr(active_cfg.imu_hz);

	return 0;
}

void sensor_manager_configure(const struct capture_config *cfg)
{
	k_mutex_lock(&cfg_mutex, K_FOREVER);
	active_cfg = *cfg;
	k_mutex_unlock(&cfg_mutex);

	if (cfg->imu_hz > 0) {
		bmi270_sensor_set_odr(cfg->imu_hz);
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
	uint16_t imu_hz    = active_cfg.imu_hz;
	uint16_t env_int_s = active_cfg.env_interval_s;
	k_mutex_unlock(&cfg_mutex);

	if (imu_hz > 0) {
		bmi270_sensor_start();
	}
	if (env_int_s > 0) {
		bme280_sensor_start();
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
