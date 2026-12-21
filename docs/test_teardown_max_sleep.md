# Test teardown — max-sleep current floor

Record of a measurement session (2026-08-24): remaining always-on costs were stripped one at a time to find the System OFF current floor, starting from the ~7.5mA active-idle figure at the end of Phase 5 (see [low_power_optimization_plan.md](low_power_optimization_plan.md)).

Result: **~100µA → ~27µA** with changes #1 + #2, then **~23µA** after the MAX17048 fix below. BME280 was already at its floor. An MCU-level pass found one more real issue: UARTE0 left permanently enabled.

Current state of each change:

| Change | Status |
|---|---|
| #1 Logging/console off | Moved to `release.conf` (opt-in). `prj.conf` is the debug profile again. |
| #2 BMI270 motion-wake disarmed | Reverted. Board wakes on motion. |
| #3 Flash rail never powered | Reverted. `flash_vdd` is now a `power-domain-gpio`: rail on only during flash ops. |
| MAX17048 sleep ordering | Real fix, kept. |
| UARTE0 (`CONFIG_SERIAL=n`) | Real fix, kept in `release.conf`. |

---

## 1. Logging/console fully killed — now in `release.conf`

```diff
-CONFIG_LOG=y
-CONFIG_LOG_DEFAULT_LEVEL=3
-CONFIG_UART_CONSOLE=y
-CONFIG_PRINTK=y
+CONFIG_LOG=n
+CONFIG_UART_CONSOLE=n
+CONFIG_USE_SEGGER_RTT=n
+CONFIG_PRINTK=n
```

Board defconfig turns on both `UART_CONSOLE` and `USE_SEGGER_RTT`, and Zephyr's logging subsystem defaults `LOG_BACKEND_UART`/`LOG_BACKEND_RTT` to `y` off the back of those — so every `LOG_INF` in the app was going out over both backends continuously. During the test this was baked directly into `prj.conf`. It now lives in `release.conf` (together with the UARTE0 fix below), so a plain `west build` is the debug build again and measurements use `-DEXTRA_CONF_FILE=release.conf`.

RTT specifically also needs a J-Link physically attached to work at all, and J-Link attached skews current readings on its own (Phase 3 methodology note) — so this also removes that measurement confound.

---

## 2. BMI270 motion-wake permanently disarmed — REVERTED (2026-08-24)

The early `return;` below was deleted, `bmi270_sensor_arm_motion_wake()` arms normally again and the board wakes from System OFF on movement. Kept as a record of the test.

---

### Original test change (for reference, no longer active)

```diff
 void bmi270_sensor_arm_motion_wake(void)
 {
+	/* TEMPORARY - power budget test (2026-08-24): skip arming entirely,
+	 * so BMI270 stays PM-suspended (ACC_EN=0/GYR_EN=0, its default
+	 * post-init/post-suspend state) through System OFF instead of
+	 * running the any-motion engine at 25Hz continuously. Board will
+	 * NOT wake on motion while this is in - only for measuring how much
+	 * System OFF current the continuous accel sampling actually costs.
+	 * Revert by deleting this early return. */
+	return;
+
 	if (!bmi270_dev) {
 		return;
 	}
```

Every call site (`sensor_manager_init()`, and `sensor_manager_stop()` re-arming after a capture session) now no-ops immediately. BMI270 is left in its PM-suspended default (`ACC_EN=0`/`GYR_EN=0`) for the life of the process instead of running the any-motion engine at 25Hz. This isolates how much of the ~7.5mA active-idle figure was the continuous accel sampling, separate from the `i2c_vdd` pull-up hold the rest of Phase 5 already dealt with.

**Consequence**: no interrupt source left armed on INT1 → System OFF (`main.c`, item 10) has nothing to wake it once asleep. Fine for a current-draw snapshot; not usable as-is for anything that needs to come back.

---

## 3. Flash power domain permanently disabled — REVERTED

Caused a real bug: IMU capture came back as empty data over BLE, because `data_store.c` writes IMU samples to the unpowered QSPI flash. Replaced by a proper power domain: `flash_vdd` is a `power-domain-gpio` (same pattern as `i2c_vdd`), `w25q128jv` cascades its runtime get/put to it, and `data_store_init()` enables runtime PM on the domain. The rail is on only while a flash op is in flight and stays off through System OFF. Kept as a record of the test.

### Original test change (for reference, no longer active)

`main.c` already had a committed (pre-existing, not part of this test) `regulator_disable(flash_vdd_dev)` call right before `sys_poweroff()` — the rail was already being dropped for the duration of every System OFF window. That part was already in place before this test and is unrelated to it.

What this test adds: `regulator-boot-on;` removed from the `flash_vdd` node in the board dts.

```diff
 	flash_vdd: regulator-flash-vdd {
 		compatible = "regulator-fixed";
 		regulator-name = "VDD_FLASH_EN";
 		enable-gpios = <&gpio0 7 GPIO_ACTIVE_HIGH>;
-		regulator-boot-on;
+		/* regulator-boot-on removed - test only */
 		startup-delay-us = <10000>;
```

Without `regulator-boot-on` and with nothing in the app ever calling `regulator_enable(flash_vdd_dev)`, the rail now never comes up on **any** boot — not just stays off through the System OFF window like it already did. Permanently off, same "temporarily forever" pattern as change #2 above. `main.c`'s `regulator_disable()` call is now redundant (nothing left to disable) but harmless, left in place.

**Consequence**: QSPI NOR flash (NVS + ENV data ring, `data_store.c`) will not work at all — every flash op will fail. Fine for a current-draw snapshot; not usable as-is for anything that needs to persist data.

---

## BME280 — checked, already at floor, no change made

Asked whether BME280 needed forcing into deep sleep too. It doesn't — already there whenever idle, no code change possible/needed:

- Upstream driver (`zephyr/drivers/sensor/bosch/bme280/bme280.c:385-394`) writes `CTRL_MEAS = BME280_MODE_SLEEP (0x00)` on `PM_DEVICE_ACTION_SUSPEND` — this **is** the chip's lowest-power state (sleep/forced/normal are the only three modes; nothing below sleep exists to force).
- `bme280` node already has `zephyr,pm-device-runtime-auto` (`boards/lpd52840_nrf52840.overlay:53`), same mechanism proven for bmi270 — boot-time auto-suspend fires it into sleep mode right after init.
- `sensor_manager.c`'s `env_claimed` bool correctly brackets `bme280_sensor_start()`/`stop()`, so the matching `pm_device_runtime_put()` (→ SUSPEND → sleep-mode write) always fires when a capture session ends.

Net: with no capture running (the state under test here), BME280 is already sitting at `CTRL_MEAS=0x00` before `sys_poweroff()` is ever called. Explains why change #3 (flash) barely moved the reading — the `i2c_vdd` rail and both sensors on it were already fully parked before this test began.

---

## MAX17048 (battery gauge) — real bug found and fixed, not just checked

Unlike BME280, this one wasn't already fine. `ble_service.c`, `ble_service_on_disconnected()` — order-of-operations bug:

```diff
-	/* Release the vote taken in ble_service_on_connected(). */
-	pm_device_runtime_put(i2c_vdd_dev);
-
-	battery_gauge_sleep();
+	battery_gauge_sleep();
+
+	/* Release the vote taken in ble_service_on_connected(). */
+	pm_device_runtime_put(i2c_vdd_dev);
```

`sensor_manager_stop()` (called a few lines earlier in the same handler) already drops IMU/ENV's own `i2c_vdd` domain claims when a capture session was running. By the time the old code reached `pm_device_runtime_put(i2c_vdd_dev)`, that call was very likely the *last* claim on the domain — releasing it cuts the I2C pull-ups immediately. `battery_gauge_sleep()` then ran its `CONFIG.SLEEP` write against a dead bus, silently NACKed (`-5`, same failure mode already called out in the `i2c_vdd_dev` comment on `battery_gauge_init()`), and the gauge was left actively converting — never actually asleep — for the entire disconnected / advertising / System OFF window, every single disconnect.

MAX17048 has no lower-power state than `CONFIG.SLEEP=1` (halts ADC conversion, ~2-3µA typical vs ~23µA active per common reference implementations — no datasheet locally to confirm exact numbers, see existing bit-position caveat in `battery_gauge.c`). Fix is just reordering the two calls so the sleep write happens while the domain claim from `on_connected()` is still held, then release. `battery_gauge_init()`'s own get-before-write/put-after ordering was already correct — this bug was only in the disconnect path.

**Not test-only** — real fix, kept. Field-measured: ~27µA → ~23µA.

---

## MCU-level pass — checked against a Nordic low-power checklist

Skipped the wake-source-optimization part (GPIOTE vs SENSE current, motion-wake is disabled entirely in this test build anyway — not relevant right now). Checked everything else against the actual code/registers/driver source, not just docs.

**Already correct, no change needed:**
- **Unused-pin Hi-Z** (`configure_unused_pins_hiz()` in `main.c`) — verified against `gpio_nrfx.c:105-112`: `GPIO_DISCONNECTED` maps to `dir=INPUT` + `input=NRF_GPIO_PIN_INPUT_DISCONNECT`, i.e. it genuinely writes `PIN_CNF.INPUT=Disconnect`, not just "no pull" — this is the exact "detach the input buffer" fix the checklist calls out, already done correctly at the register level. Cross-checked the pin list against `gpio-line-names` in the board dts pin-by-pin (all 32 gpio0 + 16 gpio1 lines) — every blank/NFC pin is in the list, every named/reserved pin is correctly excluded.
- **RESET pin** — `&uicr { gpio-as-nreset; }`, never driven low by app code. Not the "held low" anti-pattern the checklist warns about.
- **DC/DC regulator** — `CONFIG_BOARD_ENABLE_DCDC=y` + `CONFIG_BOARD_ENABLE_DCDC_HV=y` already set (board defconfig). Already the low-current path vs. LDO.
- **LFCLK source** — `CONFIG_CLOCK_CONTROL_NRF_K32SRC_XTAL=y` (crystal, not the RC oscillator). Already correct; XL1/XL2 already excluded from the Hi-Z sweep as driver-owned.
- **Brownout/POF** — not enabled anywhere, nothing to disable.
- **CPU actually reaching idle** (the `sd_app_evt_wait()`/`power_manage()` equivalent) — `main()` calls `k_sleep(K_FOREVER)` with `CONFIG_PM=y`; grepped `src/` for `k_busy_wait`/spin loops, none found. Nothing holds the CPU out of its idle state.
- **SWD/debugger current** — can't be fixed in firmware; SWD pins aren't even in `gpio-line-names` (outside GPIO port bookkeeping entirely). Methodology: physically detach the J-Link for a real reading; every mA/µA number here assumes that.

**Real find — UARTE0 peripheral left permanently enabled, RX armed, from boot:**

`CONFIG_UART_CONSOLE=n` (already set) does **not** stop the UART peripheral itself. The legacy-shim driver init (`uart_nrfx_uarte.c:1826-1834`) unconditionally calls `nrf_uarte_enable()` + triggers `STARTRX` at boot, and `uart0` has no `zephyr,pm-device-runtime-auto` (unlike bmi270/bme280) — so it sits at `PM_DEVICE_STATE_ACTIVE` (clocked, RX-armed) for the entire process lifetime, regardless of `CONFIG_LOG=n`. Nothing in this build has called a UART API since logging got killed — pure dead weight, and plausibly one of the larger remaining contributors given it's a whole peripheral left running with nothing gating it (unlike every sensor rail, which is genuinely idle/suspended by this point).

**Fix** (release profile only): `release.conf` sets `CONFIG_SERIAL=n`, dropping the driver entirely instead of leaving it idle-but-enabled. In `main.c` the pre-poweroff console-suspend block is compiled only with `CONFIG_SERIAL` (without the driver it doesn't even link — `undefined reference to __device_dts_ord_70`), and `configure_unused_pins_hiz()` adds P0.13/P0.14 (UART_TX/RX) to the Hi-Z sweep only when `CONFIG_SERIAL=n`, since nothing owns them then.

Verified with a pristine build. **FLASH 150108B → 148500B (-1608B), RAM 52378B → 52250B (-128B)** — confirms the UART driver genuinely dropped out of the build, not a no-op.

**Open, needs hardware/schematic confirmation, not firmware-checkable**: `CONFIG_BOARD_ENABLE_DCDC_HV=y` implies this board feeds VDDH (battery voltage) directly into the chip's HV buck — no `regulator-hv`/`REGOUT0` devicetree node exists in this Zephyr version to cross-check against, and there's no local schematic to confirm the wiring matches. Plausible/expected for a battery-powered design with a fuel gauge on board, but unverified from source alone — flagging rather than guessing.

Not field-measured on its own.
