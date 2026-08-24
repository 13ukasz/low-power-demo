#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/logging/log.h>

#include "ble/ble_service.h"
#include "sensors/sensor_manager.h"
#include "sensors/battery_gauge.h"
#include "storage/data_store.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/* ── System OFF + advertising window (Phase 5 items 10 & 12) ─────────
 * nRF52 System OFF is not a resumable sleep state - RAM and all
 * peripherals except the always-on GPIO/SENSE logic lose power. Waking
 * via GPIO is a full hardware RESET, not an ISR that runs while asleep;
 * execution restarts from the reset vector, i.e. main() runs again from
 * scratch. There's no code that runs "in the interrupt that wakes it
 * up" the way there would be for a resumable sleep state - the nearest
 * equivalent is checking the reset-cause register at the top of the
 * next boot, which is what wake_cause_log() below does.
 *
 * Unified model (replaces the earlier separate "30s fast/slow adv duty
 * cycle" + "60s idle timeout" mechanisms): advertising starts at boot
 * and after every disconnect, always at the slow interval (see
 * adv_param below), with a single ADV_WINDOW_S timer running alongside
 * it. Connect within the window -> timer cancelled, stay awake as long
 * as connected. No connect within the window -> System OFF. Motion
 * (BMI270 INT1) wakes it again via a full reset, which starts a fresh
 * advertising window - this is "motion-gated advertising" (item 12),
 * implemented as sleep-between-windows rather than stay-awake-and-
 * toggle-the-radio, since the chip can be fully powered down between
 * events instead of just idling.
 *
 * BOOT_GRACE_S is a GUARD, not a trigger - System OFF can't fire until
 * this elapses at least once after boot, so there's always a window to
 * reflash/interrupt before the board can go dark (see
 * docs/low_power_optimization_plan.md Phase 5 "boot safety grace
 * period"). ADV_WINDOW_S is deliberately longer than BOOT_GRACE_S, so
 * the very first window's own timer can never fire before the grace
 * period has already elapsed - the boot_grace_elapsed check in
 * adv_sleep_work_handler() is defense-in-depth, not expected to
 * actually block anything with these constants.
 *
 * Sleep eligibility = disconnected. Capture can only be started/stopped
 * via BLE commands (ble_service.c ctrl_write()), and
 * ble_service_on_disconnected() already force-stops any running capture
 * on disconnect - so "disconnected" alone fully implies "not capturing"
 * too by the time on_disconnected() runs below. If a non-BLE capture
 * trigger is ever added, this assumption needs revisiting.
 */
#define BOOT_GRACE_S       10
#define ADV_WINDOW_S       15
#define ADV_SLEEP_RETRY_S   3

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

/* VDD_FLASH_EN (P0.7). GPIO output state persists through System OFF
 * (always-on domain, no reset until wake) - same mechanism that made
 * i2c_vdd's P0.5 hold cost current across sleep (see bmi270.c history).
 * Left alone, the QSPI NOR flash chip stays powered for the entire System
 * OFF window for nothing. Disabled explicitly below, right before
 * poweroff.
 *
 * TEMPORARY - power budget test (2026-08-24): `regulator-boot-on` was
 * removed from flash_vdd in the board dts, so this rail now never comes
 * up on ANY boot, not just stays off through System OFF - permanently
 * disabled, same "temporarily forever" pattern as bmi270's motion-wake
 * in this test (see docs/test_teardown_max_sleep.md). The
 * regulator_disable() call below is now redundant (nothing to disable)
 * but left in place, harmless. QSPI flash (NVS + ENV ring) will not
 * work at all while this is in. Revert by restoring `regulator-boot-on;`
 * in the board dts. */
static const struct device *flash_vdd_dev = DEVICE_DT_GET(DT_NODELABEL(flash_vdd));

/* Unused-pin Hi-Z (GPIO_DISCONNECTED - input buffer fully off, not just a
 * floating input with no pull, which can itself leak). Pin list is every
 * gpio0/gpio1 line left blank in lpd52840_nrf52840.dts gpio-line-names,
 * plus NFC1/NFC2 (P0.9/P0.10) - confirmed no antenna populated on this
 * board rev (needs CONFIG_NFCT_PINS_AS_GPIOS=y in prj.conf, or these two
 * stay claimed by the NFCT peripheral at the UICR level and this call
 * silently no-ops on them).
 *
 * Also includes BAT_INT (P1.9, MAX17048 ALERT) - named/reserved but never
 * actually configured by any driver in this app (no MAX17048 driver exists
 * yet, see the board dts comment on bat-int-gpios) - left floating during
 * System OFF otherwise. Not a functional loss: nothing reads it today, so
 * Hi-Z'ing it doesn't disable anything that currently works. Revisit if a
 * MAX17048 ALERT driver/handler is ever added - that would need this pin
 * left alone (or actively pulled) instead.
 *
 * Deliberately excluded: every pin actually driven/read by a live driver -
 * XL1/XL2 (crystal), VDD_I2C_EN, VDD_FLASH_EN, I2C1_SDA/SCL, BMI_INT1/2
 * (both configured by the BMI270 driver's irq-gpios, even though only
 * INT1 is wired to a trigger - INT2 is still driver-owned, not "unused"),
 * QSPI* - and RESET, SWD, SWO, which must never be reconfigured from this
 * path (RESET already isn't a plain GPIO - gpio-as-nreset in &uicr -
 * SWD/SWO aren't in the gpio-line-names list at all, they're outside
 * gpio0/gpio1's reserved-range bookkeeping entirely).
 *
 * UART_TX/RX (P0.13/14) moved INTO this list (power budget test,
 * 2026-08-24) - CONFIG_SERIAL=n now (see prj.conf), so nothing owns these
 * pins anymore; no driver will ever call pinctrl_apply_state() on them
 * again to fight this. Was previously the last real pin-level gap: still
 * "reserved" via gpio-reserved-ranges in the board dts (so the range
 * exists for anyone re-adding UART later), but that's a devicetree
 * bookkeeping construct only - doesn't stop gpio_pin_configure() below.
 */
static const struct device *gpio0_dev = DEVICE_DT_GET(DT_NODELABEL(gpio0));
static const struct device *gpio1_dev = DEVICE_DT_GET(DT_NODELABEL(gpio1));

static const uint8_t unused_pins_gpio0[] = {
	2, 3, 4, 6, 9, 10, 13, 14, 15, 16, 24, 25, 26, 27, 28, 29, 30, 31,
};
static const uint8_t unused_pins_gpio1[] = {
	1, 2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15,
};

static void configure_unused_pins_hiz(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(unused_pins_gpio0); i++) {
		int rc = gpio_pin_configure(gpio0_dev, unused_pins_gpio0[i], GPIO_DISCONNECTED);

		if (rc < 0) {
			LOG_ERR("gpio0.%u Hi-Z failed (%d)", unused_pins_gpio0[i], rc);
		}
	}
	for (size_t i = 0; i < ARRAY_SIZE(unused_pins_gpio1); i++) {
		int rc = gpio_pin_configure(gpio1_dev, unused_pins_gpio1[i], GPIO_DISCONNECTED);

		if (rc < 0) {
			LOG_ERR("gpio1.%u Hi-Z failed (%d)", unused_pins_gpio1[i], rc);
		}
	}
}

/* Forward-declared: adv_sleep_work_handler() below reschedules itself
 * (retry-after-motion-settles path), so the work item needs to exist
 * before the handler body references it by name. */
static void adv_sleep_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(adv_sleep_work, adv_sleep_work_handler);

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

static void adv_sleep_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (ble_is_connected || sensor_manager_is_running()) {
		LOG_INF("Adv window elapsed but no longer idle - skipping System OFF");
		return;
	}
	if (!boot_grace_elapsed) {
		LOG_WRN("Adv window elapsed before boot safety guard - skipping System OFF this cycle");
		return;
	}

	int rc = gpio_pin_configure_dt(&wake_pin, GPIO_INPUT);

	if (rc < 0) {
		LOG_ERR("Wake pin configure failed (%d) - aborting System OFF", rc);
		return;
	}

	/* Safety net against a sleep/wake/sleep/wake bounce: nRF52 System
	 * OFF wake is level-triggered, not edge-triggered - if the wake
	 * pin is already at its active level right now (an any-motion
	 * condition is still actively asserted, e.g. the board was just
	 * handled and hasn't settled), arming SENSE and powering off would
	 * wake it right back up instantly, paying a full boot cost for
	 * nothing. Defer a few seconds and re-check instead of committing. */
	int level = gpio_pin_get_dt(&wake_pin);

	if (level < 0) {
		LOG_ERR("Wake pin read failed (%d) - aborting System OFF", level);
		return;
	}
	if (level) {
		LOG_INF("Wake pin still active - deferring System OFF %d s", ADV_SLEEP_RETRY_S);
		k_work_reschedule(&adv_sleep_work, K_SECONDS(ADV_SLEEP_RETRY_S));
		return;
	}

	LOG_WRN("No connection within %d s - entering System OFF. "
		"Move the board (BMI270 INT1 / P0.11) to wake it.", ADV_WINDOW_S);

	rc = gpio_pin_interrupt_configure_dt(&wake_pin, GPIO_INT_LEVEL_ACTIVE);
	if (rc < 0) {
		LOG_ERR("Wake pin interrupt configure failed (%d) - aborting System OFF", rc);
		return;
	}

	LOG_WRN("System OFF now.");

	/* Console-suspend step removed (power budget test, 2026-08-24) -
	 * CONFIG_SERIAL=n now (see prj.conf), there's no UART device left to
	 * suspend; DEVICE_DT_GET_OR_NULL(DT_CHOSEN(zephyr_console)) doesn't
	 * even link once the driver's gone (undefined reference to the
	 * device ordinal). LOG_WRN above is a no-op too with CONFIG_LOG=n,
	 * kept only so this still prints something if logging is ever
	 * re-enabled for a debug build. */

	rc = regulator_disable(flash_vdd_dev);
	if (rc < 0) {
		LOG_ERR("flash_vdd disable failed (%d) - continuing to poweroff anyway", rc);
	}

	configure_unused_pins_hiz();

	sys_poweroff();
	/* unreachable */
}

static void boot_grace_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	boot_grace_elapsed = true;
	LOG_INF("Boot safety window elapsed (%d s) - System OFF now armable", BOOT_GRACE_S);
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

/* Single advertising profile at the slow interval (1-1.2s) - real-world
 * testing showed no perceptible connectability difference vs the old
 * fast interval, and slow costs less current for the window's duration.
 * Different tradeoff than the old indefinite slow-advertising case
 * though: this is now a hard ADV_WINDOW_S cutoff, not indefinite - a
 * scanning phone that misses the window needs another physical nudge
 * (motion wake) to get another chance, rather than eventually catching
 * a sparser but never-ending advertisement.
 */
static const struct bt_le_adv_param adv_param =
	BT_LE_ADV_PARAM_INIT(BT_LE_ADV_OPT_CONNECTABLE,
			     BT_GAP_ADV_SLOW_INT_MIN,
			     BT_GAP_ADV_SLOW_INT_MAX, NULL);

static void adv_start(void)
{
	int rc = bt_le_adv_start(&adv_param, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));

	if (rc) {
		LOG_ERR("Adv start failed (%d)", rc);
		return;
	}

	k_work_reschedule(&adv_sleep_work, K_SECONDS(ADV_WINDOW_S));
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
	 * Cancel the pending sleep-window timer so it doesn't fire and
	 * try to enter System OFF while we're connected. */
	k_work_cancel_delayable(&adv_sleep_work);

	ble_is_connected = true;

	ble_service_on_connected(conn);
}

static void on_disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_INF("Disconnected (reason 0x%02X)", reason);
	ble_service_on_disconnected();

	/* ble_service_on_disconnected() above already force-stopped any
	 * running capture, so sensor_manager_is_running() is accurate. */
	ble_is_connected = false;

	/* Fresh advertising window on every disconnect. */
	adv_start();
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

	/* Every boot is either cold-start or a System-OFF wake (both are a
	 * full reset - see the comment block above). GPIO PIN_CNF is in the
	 * always-on domain and isn't touched by a wake-reset, so whatever
	 * this call did before poweroff would already still hold - this
	 * boot-time call exists so the same Hi-Z state is also established
	 * on a genuine cold boot / pin reset, where PIN_CNF is at its POR
	 * default instead. */
	configure_unused_pins_hiz();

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

	adv_start();

	LOG_INF("Advertising as '%s'", CONFIG_BT_DEVICE_NAME);

	LOG_INF("Boot safety window: %d s before System OFF is armable", BOOT_GRACE_S);
	k_work_schedule(&boot_grace_work, K_SECONDS(BOOT_GRACE_S));

	/* Main thread has nothing left to do — all work happens in
	 * sensor/BLE threads. Sleep forever instead of a periodic 30s
	 * wake that does nothing but keep the core from settling. */
	k_sleep(K_FOREVER);

	return 0;
}
