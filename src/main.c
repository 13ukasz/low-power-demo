#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/logging/log.h>

#include "ble/ble_service.h"
#include "sensors/sensor_manager.h"
#include "sensors/battery_gauge.h"
#include "storage/data_store.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/* ── System OFF (Phase 5 item 10) ────────────────────────────────────
 * nRF52 System OFF is not a resumable sleep state - RAM and all
 * peripherals except the always-on GPIO/SENSE logic lose power. Waking
 * via GPIO is a full hardware RESET, not an ISR that runs while asleep;
 * execution restarts from the reset vector, i.e. main() runs again from
 * scratch. There's no code that runs "in the interrupt that wakes it
 * up" the way there would be for a resumable sleep state - the nearest
 * equivalent is checking the reset-cause register at the top of the
 * next boot, which is what wake_cause_log() below does.
 *
 * Two independent timers gate entry:
 *  - Boot grace (BOOT_GRACE_S): a GUARD, not a trigger. System OFF can't
 *    fire until this elapses on every boot, so there's always a window
 *    to reflash/interrupt before the board can go dark - see
 *    docs/low_power_optimization_plan.md Phase 5 "boot safety grace
 *    period". Confirmed working via an earlier unconditional bring-up
 *    test (see changelog); this is the same window repurposed as a
 *    guard for the real trigger below instead of a forced sleep.
 *  - Idle timeout (IDLE_TIMEOUT_S): the real trigger. Rearmed on every
 *    BLE connect/disconnect. Only fires if still disconnected when it
 *    expires.
 *
 * Sleep eligibility = disconnected AND not capturing. Capture can only
 * be started/stopped via BLE commands (ble_service.c ctrl_write()), and
 * ble_service_on_disconnected() already force-stops any running capture
 * on disconnect - so "disconnected" alone fully captures both
 * conditions by the time on_disconnected() runs below. If a non-BLE
 * capture trigger is ever added, this assumption needs revisiting.
 */
#define BOOT_GRACE_S    10
#define IDLE_TIMEOUT_S  60

static bool boot_grace_elapsed;
static bool ble_is_connected;

/* Reuses BMI270 INT1 (P0.11, active low) - already confirmed firing
 * correctly for runtime any-motion detection (see bmi270.c). Read via
 * the zephyr_user generic reference, not the driver's own irq-gpios,
 * so we don't fight the sensor trigger API's GPIOTE channel - by the
 * time we reprogram this pin for level/SENSE wake, right before
 * poweroff, nothing else needs its runtime interrupt config anymore. */
static const struct gpio_dt_spec wake_pin =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), bmi_int1_gpios);

static void wake_cause_log(void)
{
	uint32_t cause = 0;

	hwinfo_get_reset_cause(&cause);
	hwinfo_clear_reset_cause();

	if (cause & RESET_LOW_POWER_WAKE) {
		LOG_WRN("Boot cause: woke from System OFF (GPIO/SENSE, board moved)");
	} else {
		LOG_INF("Boot cause: normal reset (cause bitmask 0x%08x)", cause);
	}
}

static void idle_sleep_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (ble_is_connected || sensor_manager_is_running()) {
		LOG_INF("Idle timeout fired but no longer idle - skipping System OFF");
		return;
	}

	LOG_WRN("Idle %d s (disconnected, not capturing) - entering System OFF. "
		"Move the board (BMI270 INT1 / P0.11) to wake it.", IDLE_TIMEOUT_S);

	int rc = gpio_pin_configure_dt(&wake_pin, GPIO_INPUT);

	if (rc < 0) {
		LOG_ERR("Wake pin configure failed (%d) - aborting System OFF", rc);
		return;
	}

	rc = gpio_pin_interrupt_configure_dt(&wake_pin, GPIO_INT_LEVEL_ACTIVE);
	if (rc < 0) {
		LOG_ERR("Wake pin interrupt configure failed (%d) - aborting System OFF", rc);
		return;
	}

	const struct device *cons = DEVICE_DT_GET_OR_NULL(DT_CHOSEN(zephyr_console));

	if (cons && device_is_ready(cons)) {
		(void)pm_device_action_run(cons, PM_DEVICE_ACTION_SUSPEND);
	}

	LOG_WRN("System OFF now.");

	sys_poweroff();
	/* unreachable */
}

static K_WORK_DELAYABLE_DEFINE(idle_sleep_work, idle_sleep_work_handler);

/* Re-evaluate whether the idle-sleep timer should be running. Called on
 * every connect/disconnect. No-op until the boot grace guard elapses. */
static void idle_sleep_rearm(void)
{
	if (!boot_grace_elapsed) {
		return;
	}

	if (ble_is_connected || sensor_manager_is_running()) {
		k_work_cancel_delayable(&idle_sleep_work);
	} else {
		k_work_reschedule(&idle_sleep_work, K_SECONDS(IDLE_TIMEOUT_S));
	}
}

static void boot_grace_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	boot_grace_elapsed = true;
	LOG_INF("Boot safety window elapsed (%d s) - System OFF now armable", BOOT_GRACE_S);
	idle_sleep_rearm();
}

static K_WORK_DELAYABLE_DEFINE(boot_grace_work, boot_grace_work_handler);

/* ── Advertising data ────────────────────────────────────────── */

static const uint8_t svc_uuid_adv[] = {
	BT_UUID_128_ENCODE(0xA0B40000, 0xC5A3, 0xF393, 0xE0A9, 0xE50E24DCCA9EULL)
};

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA(BT_DATA_UUID128_ALL, svc_uuid_adv, sizeof(svc_uuid_adv)),
};

static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE,
		CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

/* ── Advertising duty cycle ───────────────────────────────────────
 * Start fast (quick discovery right after boot/disconnect - someone
 * is likely trying to pair). If nobody connects within the window,
 * drop to the slow interval so the radio wakes far less often while
 * sitting unconnected for a long stretch.
 */
#define ADV_FAST_WINDOW K_SECONDS(30)

static const struct bt_le_adv_param adv_param_fast =
	BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_CONNECTABLE,
			     BT_GAP_ADV_FAST_INT_MIN_2,
			     BT_GAP_ADV_FAST_INT_MAX_2, NULL);

static const struct bt_le_adv_param adv_param_slow =
	BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_CONNECTABLE,
			     BT_GAP_ADV_SLOW_INT_MIN,
			     BT_GAP_ADV_SLOW_INT_MAX, NULL);

static void adv_slow_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	int rc = bt_le_adv_stop();

	if (rc && rc != -EALREADY) {
		LOG_ERR("Adv stop before slow-switch failed (%d)", rc);
		return;
	}

	rc = bt_le_adv_start(&adv_param_slow, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
	if (rc) {
		LOG_ERR("Slow adv start failed (%d)", rc);
	} else {
		LOG_INF("Advertising dropped to slow duty cycle");
	}
}

static K_WORK_DELAYABLE_DEFINE(adv_slow_work, adv_slow_work_handler);

static void adv_start_fast(void)
{
	int rc = bt_le_adv_start(&adv_param_fast, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));

	if (rc) {
		LOG_ERR("Fast adv start failed (%d)", rc);
		return;
	}

	k_work_reschedule(&adv_slow_work, ADV_FAST_WINDOW);
}

/* ── BLE connection callbacks ────────────────────────────────── */

static void on_connected(struct bt_conn *conn, uint8_t err)
{
	if (err) {
		LOG_ERR("Connect failed (err %d)", err);
		return;
	}
	LOG_INF("Connected");

	/* Connection formed - advertising already stopped by the stack.
	 * Cancel a pending fast→slow switch so it doesn't fire later and
	 * try to restart advertising while we're connected. */
	k_work_cancel_delayable(&adv_slow_work);

	ble_is_connected = true;
	idle_sleep_rearm();

	ble_service_on_connected(conn);
}

static void on_disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_INF("Disconnected (reason 0x%02X)", reason);
	ble_service_on_disconnected();

	/* Fresh discovery window on every disconnect. */
	adv_start_fast();

	/* ble_service_on_disconnected() above already force-stopped any
	 * running capture, so sensor_manager_is_running() is accurate here. */
	ble_is_connected = false;
	idle_sleep_rearm();
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected    = on_connected,
	.disconnected = on_disconnected,
};

/* ── Entry point ─────────────────────────────────────────────── */

int main(void)
{
	LOG_INF("=== Low-Power Demo ===");
	wake_cause_log();

	int rc = data_store_init();
	if (rc) {
		LOG_ERR("Storage init failed (%d)", rc);
	}

	rc = sensor_manager_init();
	if (rc) {
		LOG_ERR("Sensor manager init failed (%d)", rc);
	}

	rc = battery_gauge_init();
	if (rc) {
		LOG_ERR("Battery gauge init failed (%d)", rc);
	}

	rc = bt_enable(NULL);
	if (rc) {
		LOG_ERR("bt_enable failed (%d)", rc);
		return rc;
	}

	ble_service_init();

	adv_start_fast();

	LOG_INF("Advertising as '%s'", CONFIG_BT_DEVICE_NAME);

	/* TEMPORARILY DISABLED for power-consumption isolation testing -
	 * suspect bmi270_sensor_arm_motion_wake()'s permanent domain claim
	 * (never released, see sensor_manager.c) is the real cause of
	 * elevated idle current, not System OFF itself. Re-enable by
	 * uncommenting once that's confirmed/ruled out. */
	// LOG_INF("Boot safety window: %d s before System OFF is armable", BOOT_GRACE_S);
	// k_work_schedule(&boot_grace_work, K_SECONDS(BOOT_GRACE_S));

	/* Main thread has nothing left to do — all work happens in
	 * sensor/BLE threads. Sleep forever instead of a periodic 30s
	 * wake that does nothing but keep the core from settling. */
	k_sleep(K_FOREVER);

	return 0;
}
