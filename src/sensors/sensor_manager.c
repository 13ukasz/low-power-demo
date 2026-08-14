#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/logging/log.h>

#include "sensor_manager.h"
#include "bmi270.h"
#include "bme280.h"

LOG_MODULE_REGISTER(sensor_mgr, LOG_LEVEL_INF);

/* ── Shared state ────────────────────────────────────────────── */
static volatile bool          capture_running;
static struct capture_config  active_cfg = CAPTURE_CONFIG_DEFAULT;
static K_MUTEX_DEFINE(cfg_mutex);

/* Tracks which sensors actually hold a pm_device_runtime_get() from
 * sensor_manager_start(), so sensor_manager_stop() only issues the
 * matching put() - active_cfg can drift via a live reconfigure while
 * running, so it can't be trusted to mirror what was actually started. */
static bool imu_claimed;
static bool env_claimed;

/* i2c_vdd power domain (see board dts) - BMI270/BME280 cascade their own
 * pm_device_runtime_get/put() up to this automatically via their
 * power-domain DT link. This one direct enable() call is the only place
 * that needs the domain device itself. */
static const struct device *i2c_vdd_dev = DEVICE_DT_GET(DT_NODELABEL(i2c_vdd));

/* ── Public API ──────────────────────────────────────────────── */

int sensor_manager_init(void)
{
	bmi270_sensor_init();
	bme280_sensor_init();

	/* Boot-time sensor detection above needs the domain physically up
	 * (it boots ACTIVE, see board dts). Enabling runtime PM on it now,
	 * while ACTIVE, synchronously suspends it (cuts the rail) as part
	 * of enable() itself - the same "drop the boot ref, go idle" step
	 * the old regulator-based design did explicitly. */
	pm_device_runtime_enable(i2c_vdd_dev);

	/* Must come after the domain enable() above - see the long comment
	 * on bmi270_sensor_arm_motion_wake() for why calling it earlier
	 * silently breaks the domain claim (get() cascades to a no-op on a
	 * not-yet-runtime-tracked domain). */
	bmi270_sensor_arm_motion_wake();

	return 0;
}

void sensor_manager_configure(const struct capture_config *cfg)
{
	k_mutex_lock(&cfg_mutex, K_FOREVER);
	active_cfg = *cfg;
	k_mutex_unlock(&cfg_mutex);

	/* Only push ODR to hardware live if capture is already running -
	 * the device may be PM-suspended (rail cut) while idle, and a
	 * register write to an unpowered chip would just fail. */
	if (capture_running && cfg->imu_hz > 0) {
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
		bmi270_sensor_start(imu_hz);
		imu_claimed = true;
	}
	if (env_int_s > 0) {
		bme280_sensor_start();
		env_claimed = true;
	}

	LOG_INF("Capture started");
}

void sensor_manager_stop(void)
{
	capture_running = false;

	if (imu_claimed) {
		bmi270_sensor_stop();
		imu_claimed = false;

		/* bmi270_sensor_stop()'s SUSPEND clears ACC_EN, which also
		 * disarms motion-wake (armed separately, not tied to capture
		 * claims) - re-arm it now that the real capture session
		 * that owned the accelerometer is done with it. */
		bmi270_sensor_arm_motion_wake();
	}
	if (env_claimed) {
		bme280_sensor_stop();
		env_claimed = false;
	}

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
