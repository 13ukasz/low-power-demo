#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/logging/log.h>

#include "bmi270.h"
#include "sensor_manager.h"
#include "storage/data_store.h"

LOG_MODULE_REGISTER(bmi270_sensor, LOG_LEVEL_INF);

/* i2c_vdd power domain (see board dts) - claimed directly here, not via
 * bmi270_dev's own pm_device_runtime_get(), for the duration of the
 * any-motion arming writes only. See bmi270_sensor_arm_motion_wake(). */
static const struct device *i2c_vdd_dev = DEVICE_DT_GET(DT_NODELABEL(i2c_vdd));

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

void bmi270_sensor_start(uint16_t hz)
{
	if (!bmi270_dev) {
		return;
	}

	/* Resume (cascades to the i2c_vdd power domain if this is the
	 * first claim) before touching any register. */
	pm_device_runtime_get(bmi270_dev);
	bmi270_sensor_set_odr(hz);
	k_sem_give(&imu_start_sem);
}

void bmi270_sensor_stop(void)
{
	if (bmi270_dev) {
		pm_device_runtime_put(bmi270_dev);
	}
}

#if defined(CONFIG_BMI270_TRIGGER)
static void motion_trigger_handler(const struct device *dev,
				   const struct sensor_trigger *trig)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(trig);

	static uint32_t motion_count;

	motion_count++;
	LOG_INF("BMI270 motion IRQ #%u @ %u ms", motion_count, k_uptime_get_32());
}

/* Arms continuous low-ODR any-motion detection as a System OFF wake
 * source. Independent of capture start/stop.
 *
 * Deliberately claims i2c_vdd_dev directly instead of going through
 * pm_device_runtime_get(bmi270_dev): the latter would tie this call to
 * bmi270_pm_action()'s SUSPEND/RESUME (via the eventual matching put()),
 * which would clear ACC_EN and kill motion detection - exactly what we
 * don't want here. Real capture (bmi270_sensor_start/stop) still uses
 * the full bmi270_dev claim, since that path genuinely wants ACC_EN
 * cleared when it's done.
 *
 * The domain claim is released again right after configuring (transient,
 * not held for the whole awake window). An earlier version held it
 * permanently, reasoning that BMI270's own interrupt handling needs I2C
 * on every INT1 firing (to read+clear the interrupt-status register) and
 * that a failed read (pull-ups down, logged as "bmi270: read interrupt
 * status returned -5") might leave the latch stuck, and that nRF52's
 * level-triggered System OFF wake would then fire instantly on a stuck-
 * high pin - a sleep/wake/sleep/wake bounce paying a full boot cost each
 * cycle. That reasoning was plausible but wrong in practice: holding the
 * claim was field-confirmed to actually *break* wake entirely (no
 * electrical explanation found - P0.11/INT1 isn't multiplexed with I2C -
 * but the correlation was unambiguous via bisection) and cost an extra
 * ~90µA in System OFF itself (P0.5/VDD_I2C_EN stays driven high across
 * sys_poweroff() otherwise, since GPIO output state persists in the
 * always-on domain). Transient release, combined with the raised
 * 0.4g/150ms any-motion threshold (rare spurious triggers now) and the
 * wake-pin level-check safety net in main.c's adv_sleep_work_handler()
 * (defers sleep if the pin still reads active instead of committing),
 * is the confirmed-working combination.
 *
 * Must be called AFTER sensor_manager_init() has enabled runtime PM on
 * the i2c_vdd domain - see git history / changelog for why calling it
 * earlier silently breaks the domain claim. Also called again by
 * sensor_manager_stop() after a real capture session ends, since that
 * path's own SUSPEND clears ACC_EN and would otherwise leave motion-wake
 * disarmed until the next reboot.
 */
void bmi270_sensor_arm_motion_wake(void)
{
	/* TEMPORARY - power budget test (2026-08-24): skip arming entirely,
	 * so BMI270 stays PM-suspended (ACC_EN=0/GYR_EN=0, its default
	 * post-init/post-suspend state) through System OFF instead of
	 * running the any-motion engine at 25Hz continuously. Board will
	 * NOT wake on motion while this is in - only for measuring how much
	 * System OFF current the continuous accel sampling actually costs.
	 * Revert by deleting this early return. */
	return;

	if (!bmi270_dev) {
		return;
	}

	pm_device_runtime_get(i2c_vdd_dev);

	/* Accel only, low power-optimized ODR - just enough for the
	 * any-motion engine to have live samples. Deliberately not using
	 * bmi270_sensor_set_odr() here since that also sets gyro, which
	 * the any-motion feature never evaluates.
	 *
	 * Stayed at 25Hz after two failed attempts at 12.5Hz - both dropped
	 * current a lot but broke System OFF wake entirely (not
	 * intermittently). Register-level diagnostic (bmi270_debug_dump_anymo(),
	 * removed again below) showed INT1_MAP_FEAT routing landed correctly
	 * but ANYMO_1/ANYMO_2 (the feature config itself) read back all-zero -
	 * inconclusive though, since it's unconfirmed whether that feature-
	 * space address range is even meant to be byte-readable post-write
	 * (no BMI270 datasheet available locally). Given the write code path
	 * is identical to the working 25Hz case, this may be a chip/feature-
	 * engine minimum-ODR requirement rather than a fixable bug in this
	 * file - would need the actual datasheet to confirm either way, not
	 * another blind guess. Not revisiting without that. */
	struct sensor_value odr = { .val1 = 25, .val2 = 0 };

	sensor_attr_set(bmi270_dev, SENSOR_CHAN_ACCEL_XYZ,
			SENSOR_ATTR_SAMPLING_FREQUENCY, &odr);

	/* 0.1g/50ms (tap-level) was too sensitive in practice - easily
	 * satisfied continuously by ambient desk vibration, meaning the
	 * any-motion condition never actually clears and the wake pin
	 * stays asserted indefinitely (blocks System OFF entry forever,
	 * see main.c's wake-pin level-check safety net). 0.4g/150ms
	 * requires sustained, real motion instead of a brief ambient blip. */
	struct sensor_value thr = { .val1 = 0, .val2 = 400000 }; /* 0.4g */
	struct sensor_value dur = { .val1 = 150, .val2 = 0 };    /* 150 ms */

	sensor_attr_set(bmi270_dev, SENSOR_CHAN_ACCEL_XYZ, SENSOR_ATTR_SLOPE_TH, &thr);
	sensor_attr_set(bmi270_dev, SENSOR_CHAN_ACCEL_XYZ, SENSOR_ATTR_SLOPE_DUR, &dur);

	struct sensor_trigger motion_trig = {
		.type = SENSOR_TRIG_MOTION,
		.chan = SENSOR_CHAN_ACCEL_XYZ,
	};

	int rc = sensor_trigger_set(bmi270_dev, &motion_trig, motion_trigger_handler);

	if (rc) {
		LOG_ERR("BMI270 motion trigger set failed (%d)", rc);
	} else {
		LOG_INF("BMI270 motion trigger armed (0.4g/150ms) - move the board to test");
	}

	pm_device_runtime_put(i2c_vdd_dev);
}
#else
void bmi270_sensor_arm_motion_wake(void)
{
}
#endif /* CONFIG_BMI270_TRIGGER */
