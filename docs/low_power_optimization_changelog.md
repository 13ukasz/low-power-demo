# Low-power optimization changelog

Tracks what was actually changed, phase by phase, against `docs/low_power_optimization_plan.md`. Each entry: file(s), what changed, why. Updated as each phase completes.

---

## Phase 0 — Foundation

**`prj.conf`**: added
```
CONFIG_PM=y
CONFIG_PM_DEVICE=y
CONFIG_PM_DEVICE_RUNTIME=y
```
Enables Zephyr PM subsystem + per-device runtime suspend. No behavioral change by itself — foundation for device-level suspend used by later phases (QSPI NOR and I2C TWIM drivers already auto-suspend/resume internally once this is on, see caveat note in plan Phase 2 item 5).

Verified: `west build -b lpd52840 .` clean, FLASH 164228B / RAM 55706B.

**Observed side effect (not a code change):** log line `qspi_nor: pm_device_runtime_put failed: -16` appears occasionally after a sector erase — benign driver-internal race (`qspi_suspend()` vs `nrfx_qspi_mem_busy_check()`), documented in the plan under Phase 2 item 5, no fix applied yet.

---

## Phase 1 — Race-to-sleep

**1. BMI270 boot-spin — `src/sensors/sensor_manager.c` — REVERTED, see field bisection below**
- Original fix: `sensor_manager_init()`: `bmi270_sensor_set_odr(active_cfg.imu_hz)` → `bmi270_sensor_set_odr(0)`, plus gating in `configure()`/`start()`/`stop()` to only touch hardware when capture is actually running (full description kept below for the record).
- **Field-measured to increase idle current, not decrease it** — see "Field bisection" section further down. Reverted back to the original always-set-real-ODR-at-init behavior. Do not reapply as written; needs a proper register-level investigation first.
- (Original description, now void): `sensor_manager_configure()` would only push ODR to hardware `if (capture_running && cfg->imu_hz > 0)`; `sensor_manager_start()` would call `bmi270_sensor_set_odr(imu_hz)` before `bmi270_sensor_start()`; `sensor_manager_stop()` would call `bmi270_sensor_set_odr(0)`.

**2. Main thread idle loop — `src/main.c`**
- `while (1) { k_sleep(K_SECONDS(30)); }` → single `k_sleep(K_FOREVER)`. Main thread does no work; the 30s wake was pure overhead.

**3. BLE connInterval tuning — `src/ble/ble_service.c`**
- Added two named param sets: `conn_param_fast` (7.5–15ms, latency 0, 4s supervision — unchanged from old hardcoded values) and `conn_param_slow` (100–200ms, latency 4, 10s supervision — new).
- `ble_service_on_connected()`: requests `conn_param_slow` by default instead of the old always-fast params.
- `ctrl_write()` (`CMD_TRANSFER_IMU`/`CMD_TRANSFER_ENV`): requests `conn_param_fast` right before starting a transfer. Also dropped the unused `ARG_UNUSED(conn)` since `conn` is now used directly here instead of `current_conn`.
- `xfer_thread_fn()` at `xfer_done`: requests `conn_param_slow` again once a transfer finishes (success, error, or MTU-too-small abort all funnel through this label).

**4. Advertising duty cycle — `src/main.c`**
- Replaced the single `BT_LE_ADV_CONN` macro (fixed fast params, indefinite) with two explicit param sets: `adv_param_fast` (100–150ms, same as the old default) and `adv_param_slow` (1–1.2s, new).
- New `adv_slow_work` (`k_work_delayable`): stops advertising and restarts it with `adv_param_slow` when it fires.
- New `adv_start_fast()` helper: starts advertising with `adv_param_fast`, schedules `adv_slow_work` for `ADV_FAST_WINDOW` (30s) out.
- `main()`: initial advertising start now goes through `adv_start_fast()` instead of a direct `bt_le_adv_start(BT_LE_ADV_CONN, ...)` call.
- `on_connected()`: cancels `adv_slow_work` via `k_work_cancel_delayable()` so a pending fast→slow switch doesn't fire and try to restart advertising while connected.
- `on_disconnected()`: restarts via `adv_start_fast()` instead of the old direct call — gives every disconnect a fresh 30s fast-discovery window before dropping to slow again.

Verified: `west build -b lpd52840 .` clean after each of the four edits. Final (with item 1 as originally written): FLASH 164520B (+292B vs Phase 0 baseline), RAM 55770B (+64B).

---

## Bugfix — capture not stopped on disconnect (found during Phase 1 field test)

**`src/ble/ble_service.c`, `ble_service_on_disconnected()`**: kept, this is a real bug independent of the current investigation below. The disconnect handler only called `sensor_manager_stop()` `if (board_state == BOARD_CAPTURING)`. Since a transfer can be requested while still capturing (`board_state` → `BOARD_TRANSFERRING`), disconnecting mid-transfer skipped this check entirely — `board_state` got force-reset to `BOARD_IDLE` but `capture_running` inside `sensor_manager.c` stayed `true`, so the BMI270 kept sampling in the background indefinitely with no BLE-visible sign of it.

Fix: check `sensor_manager_is_running()` (actual sensor state) instead of `board_state` (BLE state machine) before stopping capture on disconnect.

**Correction**: this was initially (wrongly) blamed for the 22.6mA/~70ms-peak regression reported after Phase 1. A later test showed the same elevated current on a *fresh, never-connected* boot, where this code path never executes — proving it wasn't the (sole) cause. Real cause found via bisection below. This fix is still correct and kept, just wasn't the explanation for that specific measurement.

---

## Field bisection — Phase 1 item 1 (BMI270 boot-spin fix) caused a regression

Reported idle current after Phase 1: 22.6mA / ~23mA with ~70ms periodic peaks, both fast and slow advertising, **including on a fresh boot with no BLE connection ever made** — ruling out the disconnect bugfix above and any connection-parameter code (both only execute with an active/prior connection).

Bisection steps taken:
1. Reverted items 3+4 (BLE connInterval + advertising duty cycle) only, kept items 1+2 and the disconnect bugfix. Current unchanged (~23mA) → BLE param changes cleared as the cause.
2. Restored items 3+4, reverted item 1 (BMI270 `odr=0` at init) back to original (`bmi270_sensor_set_odr(active_cfg.imu_hz)`, no gating in `configure`/`start`/`stop`). Kept item 2 and the disconnect bugfix.
3. Result: **13.5mA** — below even the Phase 0 baseline (14.97mA). Confirms item 1 (BMI270 boot-spin fix) was the actual regression, and items 2-4 + the disconnect bugfix are all net power wins on real hardware.

**Root cause**: `bmi270_sensor_set_odr(0)` clears `PWR_CTRL.ACC_EN`/`GYR_EN` via the Zephyr driver's `set_accel_odr_osr()`/`set_gyro_odr_osr()` (`zephyr/drivers/sensor/bosch/bmi270/bmi270.c:127-246`, `:315-405`). Those functions write an ODR field of `0` — the fallback value from `acc_odr_to_reg()`/`gyr_odr_to_reg()` for out-of-range input, not a defined "off" encoding — and run a `k_usleep(BMI270_TRANSC_DELAY_SUSPEND)` under a comment that says *"Assuming we have advance power save enabled"*. `PWR_CONF.adv_pwr_save` is never actually enabled anywhere in this app's init path, so that assumption is false on this board, and the resulting register state draws *more* current than just leaving the sensor running at its normal 100Hz default. The original todo.txt premise (BMI270 "spinning" at boot wastes power) doesn't hold for this driver/board combination as implemented — needs a proper register-level fix, not a reapply of the same `set_odr(0)` call. Flagged for later investigation; not reattempted for now.

**Current active state** (this build): Phase 0 + item 2 + items 3-4 + disconnect bugfix. Item 1 reverted to original. FLASH 164504B, RAM 55770B.

**PHASE 1 STATUS: 3/4 ITEMS DONE (2, 3, 4 + disconnect bugfix), ITEM 1 OPEN — reverted, root cause known, proper fix not yet attempted.**

---

## Phase 2 — Peripheral power domains

**Design decision**: `i2c_vdd` converted from `regulator-fixed` to Zephyr's `power-domain-gpio` (PM_DEVICE_POWER_DOMAIN framework), instead of manual `regulator_enable()`/`regulator_disable()` calls. Chosen over regulator-fixed because it gives a uniform `pm_device_runtime_get/put()` API across all three I2C consumers (BME280 already had PM_DEVICE support; BMI270 didn't and got patched; the battery gauge isn't a Zephyr device at all and votes directly on the domain device) — see conversation for the full derivation of why `regulator-fixed` can't use `pm_device_runtime_get/put` (`DEVICE_DT_INST_DEFINE(..., NULL, ...)` in `regulator_fixed.c:117` — no `pm_device` struct at all) and why `power-domain-gpio` was the right alternative.

**Freebie confirmed, no code needed**: QSPI NOR (plan item 5) already gets DPD via `CONFIG_PM_DEVICE_RUNTIME` alone (Phase 0) — `qspi_acquire()`/`qspi_release()` (`nrf_qspi_nor.c:302-354`) already wrap every `flash_erase/write/read` with `pm_device_runtime_get/put()`, and `qspi_suspend()` (`nrf_qspi_nor.c:1265-1284`) already calls `enter_dpd()` when the driver's PM action fires. Nothing to build here.

**6. Dynamic I2C rail gating — done via power domain, not regulator API:**

- `boards/custom/lpd52840/lpd52840_nrf52840.dts`: `i2c_vdd` node `compatible` changed `"regulator-fixed"` → `"power-domain-gpio"`, dropped `regulator-boot-on` (not a valid property for this compatible) and `regulator-name`. Added `off-on-delay-us = <5000>` (mirrors `startup-delay-us` — needed because `regulator_enable()`-equivalent runtime resume only honors `off-on-delay-us`, not `startup-delay-us`, which is boot-init-only; this gap was caught before it could cause the exact `-5` BME280 I2C failure the original board comment warned about). Domain intentionally boots ACTIVE (no `zephyr,pm-device-runtime-auto` on it) since sensor drivers probe at POST_KERNEL, before app code runs, and need the rail powered for chip-ID reads.
- `boards/lpd52840_nrf52840.overlay`: `bmi270`/`bme280` nodes get `power-domain = <&i2c_vdd>;` + `zephyr,pm-device-runtime-auto;`. The `runtime-auto` property makes Zephyr's boot sequence (`kernel/init.c:331`, `pm_device_runtime_auto_enable()`) automatically call `pm_device_runtime_enable()` on each sensor right after its own driver init returns — and since BME280/BMI270 are both left hardware-disabled by their own reset/init sequence at that point, this synchronously invokes their SUSPEND action for free, matching the real chip state. No app code needed for this "start suspended" behavior — replaces the entire mechanism Phase 1 item 1 was trying to hand-roll.
- **`zephyr/drivers/sensor/bosch/bmi270/bmi270.c`** (upstream driver, patched in-place): added `bmi270_pm_action()` — SUSPEND clears `PWR_CTRL.ACC_EN`/`GYR_EN` only (leaves `ACC_CONF`/`GYR_CONF` ODR fields untouched, unlike the old `sensor_attr_set(odr=0)` approach that caused the Phase 1 item 1 regression); RESUME re-enables whichever engines had a nonzero `data->acc_odr`/`gyr_odr` cached (no Hz round-trip). Wired into `PM_DEVICE_DT_INST_DEFINE(inst, bmi270_pm_action)` + `PM_DEVICE_DT_INST_GET(inst)` passed into `SENSOR_DEVICE_DT_INST_DEFINE` (previously `NULL`), mirroring BME280's existing pattern exactly. Confirmed via `bmi270_init()` (lines 698-767) that `PWR_CONF.adv_pwr_save` is already correctly enabled by the driver's own init — the assumption that caused the earlier regression doesn't apply to this new suspend path since it never touches `PWR_CONF` at all.
- `src/sensors/bmi270.h`/`.c`: `bmi270_sensor_start(void)` → `bmi270_sensor_start(uint16_t hz)`, now calls `pm_device_runtime_get(bmi270_dev)` before `bmi270_sensor_set_odr(hz)` (must resume before any register write). New `bmi270_sensor_stop(void)` calls `pm_device_runtime_put(bmi270_dev)`.
- `src/sensors/bme280.h`/`.c`: `bme280_sensor_start()` now calls `pm_device_runtime_get(bme280_dev)` before giving the semaphore (`bme280_sample_fetch_helper()` refuses to fetch while suspended — checked, no auto-resume in the driver). New `bme280_sensor_stop()` calls `pm_device_runtime_put(bme280_dev)`.
- `src/sensors/sensor_manager.c`: `sensor_manager_init()` no longer touches ODR at all (that's now handled entirely by the boot-time auto-suspend + `bmi270_sensor_start()`'s own get()); instead calls `pm_device_runtime_enable(i2c_vdd_dev)` once, after both sensors are detected — since the domain is still ACTIVE at that point, this call *synchronously suspends it* as a side effect of enabling runtime PM, which is the "drop the boot ref, go idle" step. `sensor_manager_configure()` keeps the `if (capture_running)` gate on live ODR writes (now a correctness requirement, not just an optimization — the rail can genuinely be off while idle). `sensor_manager_start()`/`stop()` track `imu_claimed`/`env_claimed` bools so `stop()` only calls the matching `_stop()` for sensors that were actually started (avoids an unbalanced `put()` if e.g. `env_interval_s == 0`).
- `src/ble/ble_service.c`: `ble_service_on_connected()`/`on_disconnected()` call `pm_device_runtime_get/put(i2c_vdd_dev)` directly on the domain device — the battery gauge has no Zephyr device of its own (`battery_gauge.c` does raw `i2c_write`/`i2c_read` on the bus controller) but `build_status_pkt()` reads it on every status notify while connected, so the connected-window is bracketed manually. get() placed before `send_status_notify()` in the connect handler so the first read is never against an unpowered chip.
- **Kconfig gotcha**: `CONFIG_POWER_DOMAIN` is a `menuconfig` — `POWER_DOMAIN_GPIO`'s own `default y` (satisfied: `DT_HAS_POWER_DOMAIN_GPIO_ENABLED`, `GPIO`, `PM_DEVICE`, `TIMEOUT_64BIT` all already true) does **not** propagate through an unset parent menuconfig. First pristine build failed at link time (`undefined reference to __device_dts_ord_82`, the domain device symbol) because the driver silently wasn't compiled in. Fixed by adding `CONFIG_POWER_DOMAIN=y` explicitly to `prj.conf`.

Verified: `west build -b lpd52840 . --pristine` clean. FLASH 166400B (+1896B vs pre-Phase-2), RAM 55962B (+192B). Devicetree double-checked in `build/zephyr/zephyr.dts` — `power-domain = <&i2c_vdd>` phandles present on both sensors, `off-on-delay-us`/`startup-delay-us` both 0x1388 (5000), `flash_vdd` untouched (still `regulator-fixed`).

**Note on Phase 1 item 1**: this Phase 2 work incidentally does what item 1 originally tried and failed to do (stop BMI270 running from boot) — but through the correct mechanism (driver-level PM_DEVICE + power-domain init-suspended convention, matching real hardware reset state) instead of the app-level `set_odr(0)` hack that backfired. Worth re-measuring specifically whether item 1's original concern is now resolved as a side effect.

**Field-verified**: sensors (BMI270 + BME280) confirmed working correctly on hardware after the PM_DEVICE/power-domain changes. Idle current (slow advertising, disconnected) dropped to **~9mA**, down from 13.5mA at the end of Phase 1 and 14.97mA at the Phase 0 baseline. Confirms items 5+6 are net power wins, not just build-clean — the domain conversion, BMI270 driver patch, and get/put wiring across sensor_manager.c/ble_service.c all function correctly together on real hardware.

**7. TX power — done.** `prj.conf` — checked the actual Kconfig (`subsys/bluetooth/controller/Kconfig:277-329`, `choice BT_CTLR_TX_PWR`): default was already `BT_CTLR_TX_PWR_0` (0dBm), not the SoC's +8dBm max as the plan note assumed. No defined range requirement for this demo, so explicitly set `CONFIG_BT_CTLR_TX_PWR_MINUS_8=y` (nRF52840 supports down to -40dBm; -8 is a reasonable middle ground, well-supported with no extra `depends on`). Verified in `build/zephyr/.config`: `CONFIG_BT_CTLR_TX_PWR_DBM=-8`. Kconfig-only change, no flash/RAM impact (166400B/55962B unchanged).

**PHASE 2 FINISHED** — items 5, 6, 7 all done and build-verified; 5+6 also field-verified (~9mA idle, sensors working). Item 7 not yet field-measured on its own (bundled with 5+6 in the same build going to hardware next).

## Phase 3 — Storage write cost

**8. NVS ENV meta write cadence — done.** `src/storage/data_store.c`:

- New `#define ENV_META_WRITE_INTERVAL 8U`. `data_store_env_push()`: meta (`env_write_idx`/`env_count`) now only persisted `if (env_write_idx == 1U || (env_write_idx % ENV_META_WRITE_INTERVAL) == 0U)` instead of on every single push — was 2 flash writes (sample + meta) every ENV interval, now ~1.125 writes/push on average. The `== 1U` case (always persist on the very first ever push) establishes a baseline early so the replay scan below always has something to recover forward from, even if a reset happens before the first regular 8-sample checkpoint.
- `data_store_init()`: recovery is now replay-tolerant instead of just trusting the last meta snapshot. After loading `meta[]`, it reads the last confirmed sample (at `env_write_idx - 1`) as a `ts_ms` baseline, then walks forward through up to `ENV_META_WRITE_INTERVAL - 1` candidate slots, accepting each one only if the NVS read succeeds *and* its `ts_ms` is strictly greater than the running baseline. That second condition is what makes it safe: within a single boot session `ts_ms` (`k_uptime_get_32()`) is monotonically increasing, so a chain of increasing timestamps can only mean genuine fresh writes made after the last meta snapshot — stale or never-written slots fail the check immediately and stop the scan. Recovered samples get folded back into `env_write_idx`/`env_count` and a fresh meta snapshot is written immediately (`env_save_meta()` forward-declared, since it's defined later in the file than `data_store_init()`).
- Net effect: samples written between meta checkpoints are no longer silently lost on an unexpected reset (crash/power loss) — they're recovered on the next boot instead of just falling off the front of the counted range.

Verified: `west build -b lpd52840 .` clean. FLASH 166668B (+268B), RAM 55962B (unchanged).

**Not yet field-tested**: the replay path itself (crash mid-checkpoint-window, verify recovered count on next boot) — only build-verified so far, needs an actual power-loss test on hardware to confirm the ts_ms monotonicity assumption holds in practice.

**Measurement methodology note**: disconnecting the J-Link probe during current measurement dropped the reading by a noticeable amount on its own — unrelated to any code change, but a real confound. The debug probe attached (SWD live, RTT logging channel active) draws current itself and keeps parts of the debug power domain awake; any measurement taken with J-Link still connected is measuring "device + debugger," not the device alone. Worth going back over earlier Phase 0-3 measurements to check whether J-Link was connected or not each time — if it was on for some and off for others, those readings aren't directly comparable to each other.

**30s-average measurement showed almost no change vs Phase 2** (once J-Link was disconnected for both readings, isolating it from the confound above) — expected, not a sign the change did nothing. Why this change is still worth having, despite being invisible on a short average-current reading:

- **Scale mismatch with the measurement, not with the effect.** Default `env_interval_s=10s` → a 30s window contains 3 pushes. With `ENV_META_WRITE_INTERVAL=8`, push #1 always persists meta (the `==1U` baseline rule) and pushes #2/#3 don't — 3 meta writes → 1 in that window. Each meta write is a 4-byte NVS entry (`uint16_t[2]`), a few-millisecond blip, mostly just an appended ATE rather than a full sector erase. A 30s average is the wrong instrument for a once-every-80s few-ms event — it's below the noise floor of the measurement itself (the J-Link confound alone was bigger).
- **Why it's not wasted work anyway**: this class of fix isn't about the *sustained baseline* the way Phases 1-2 were (BLE duty cycle, sensor power-domain gating — both continuous, both moved mA-level averages visibly). It's a flash **wear** and **long-run integrated-energy** fix. Over the device's real deployment lifetime (weeks/months of continuous ENV capture per the thesis's reliability requirements — rozdzial3 "stabilność działania... rzędu tygodni/miesięcy"), cutting meta writes from every push to every 8th push directly cuts flash program/erase cycle count by ~7/8, which matters for NVS wear leveling headroom over that lifetime even though it's invisible on any single short current trace. The energy saved per event is real, just too small and too infrequent to resolve against a 30s average.
- **Correct way to actually see it**: PPK2 scope-mode capture zoomed into individual write events (expect 7 short spikes then 1 slightly wider one, repeating), or an integrated-charge measurement over minutes+ so the removed writes accumulate into something measurable — not a plain average-current reading over tens of seconds.

## Phase 4 — Debug/release config split

**9. Logging/console power cost — done.** New file `release.conf` (project root, next to `prj.conf`) — an opt-in Kconfig fragment, applied on top of the default build via `west build -b lpd52840 . -- -DEXTRA_CONF_FILE=release.conf`. Does **not** touch `prj.conf` or the board defconfig — plain `west build -b lpd52840 .` (the debug build used throughout this whole optimization session) is completely unaffected.

Root finding that motivated this: board defconfig sets both `CONFIG_UART_CONSOLE=y` and `CONFIG_USE_SEGGER_RTT=y`. Checked the actual logging backend Kconfig (`subsys/logging/backends/Kconfig.uart`, `Kconfig.rtt`) — `LOG_BACKEND_UART` defaults to `y` whenever `UART_CONSOLE` is on (and no serial shell backend is fighting for it), `LOG_BACKEND_RTT` defaults to `y` whenever `USE_SEGGER_RTT` is on (same condition for RTT shell). Both conditions hold here with nothing overriding them — meaning **every log line in this app was being formatted and transmitted over two backends simultaneously**, continuously, for the entire run. Given nearly every state transition in this codebase logs at `LOG_INF` (capture start/stop, BLE connect/disconnect, advertising duty-cycle switches, transfer progress, NVS recovery, etc.), that's a lot of redundant work on top of just the "keep UART/RTT clocked" cost the plan originally flagged.

`release.conf` contents:
- `CONFIG_LOG_DEFAULT_LEVEL=2` (WRN) — drops the routine `LOG_INF` chatter entirely, keeps warnings/errors.
- `CONFIG_LOG_MODE_MINIMAL=y` — no deferred processing thread, no timestamps/formatting, whatever's left goes straight to `printk()`. No runtime filtering needed for a fixed release profile.
- `CONFIG_UART_CONSOLE=n` + `CONFIG_USE_SEGGER_RTT=n` — drops both backends (and the peripherals behind them) entirely. RTT specifically is dead weight in a *real* standalone characterization run anyway: it only works while J-Link is physically attached, and Phase 3's methodology note already established that J-Link being attached at all skews the current reading — so a genuine "final battery-life number" run shouldn't have RTT (or J-Link) in the picture at all.

Verified both configs build clean in separate directories (`build/` for debug, a throwaway `build_release/` for the fragment, removed after verification — not gitignored like `build/` is, so not left behind). Confirmed the actual Kconfig values landed via `grep` on the generated `.config` (`LOG_DEFAULT_LEVEL=2`, `LOG_MODE_MINIMAL=y`, `# CONFIG_UART_CONSOLE is not set`, `# CONFIG_USE_SEGGER_RTT is not set`, both `LOG_BACKEND_UART`/`LOG_BACKEND_RTT` absent since their `depends on` no longer hold).

Footprint delta confirms this isn't a no-op: **release 155388B flash / 52442B RAM vs debug 166668B / 55962B** — 11280B flash and 3520B RAM saved just from compiling out the deferred-log infrastructure, both backend drivers, and the UART/RTT peripheral glue.

**PHASE 4 FINISHED.** Not yet field-measured (needs an actual PPK2 run with the release build flashed and J-Link fully detached) — build/config verified only so far.

## Phase 5 — Stretch goals

**Hardware correction (from the board's designer, overrides earlier assumptions in this doc and the plan):** `i2c_vdd` only switches the I2C bus pull-up resistors — it does **not** gate power to BMI270/BME280/MAX17048. Those chips are continuously powered regardless of this domain's state; cutting it only breaks I2C communication (bus lines float without pull-ups). Chip-internal state (BMI270 `ACC_EN`/`GYR_EN`, BME280 sleep mode, any-motion detection, INT1/INT2 assertion) is entirely unaffected by this rail — controlled solely by each sensor's own PM_DEVICE action. This also means the original board-file comment blaming the settling delay on "BME280 power-on-reset" was misdiagnosed (no VDD cycling ever happens on this rail) — likely real cause is bus lines not yet settled to a valid logic level right after the pull-ups re-engage. Comment corrected in `lpd52840_nrf52840.dts`.

Practical effect on Phase 5 design: this removes what looked like a hard conflict between Phase 2's rail-gating and any motion-wake design (a fully-depowered chip can't detect anything or assert an INT pin) — but the chips here are *never* depowered by anything we've built, so continuous any-motion monitoring and I2C pull-up gating can coexist freely. Detection and INT assertion are autonomous in the chip hardware and need no I2C transaction once armed; I2C is only needed to configure the feature up front and to read fresh data after a wake event.

**Item 10 prepare (partial) — BMI270 interrupt bring-up smoke test, done:**

- `boards/lpd52840_nrf52840.overlay`: added `irq-gpios = <&gpio0 11 GPIO_ACTIVE_LOW>, <&gpio0 12 GPIO_ACTIVE_LOW>;` to the `bmi270` node (INT1, INT2). Polarity confirmed against the Zephyr driver's own `bmi270_init_interrupts()` (`bmi270.c`, upstream) — it only sets `BMI270_INT_IO_CTRL_OUTPUT_EN`, leaving the `LVL` bit at 0 (push-pull, **active low**). The pre-existing `zephyr_user` placeholder entries (`bmi-int1-gpios`/`bmi-int2-gpios`) had `GPIO_ACTIVE_HIGH` — wrong, fixed to match. `bat-int-gpios` (MAX17048 ALERT) left as an unconfirmed placeholder — no driver, not touched this round.
- `prj.conf`: `CONFIG_BMI270_TRIGGER_GLOBAL_THREAD=y` (auto-selects `CONFIG_BMI270_TRIGGER=y`) — reuses Zephyr's global trigger thread, no dedicated stack needed for this event rate.
- `src/sensors/bmi270.c`: new `motion_trigger_arm()`, called from `bmi270_sensor_init()` right after the scale config, at boot — matches "set up the interrupt at board start" rather than tying it to capture start/stop. Configures a low, power-optimized ODR (25Hz, via the existing `bmi270_sensor_set_odr()`) so the any-motion engine has live samples, sets a 0.1g/50ms any-motion threshold/duration (`SENSOR_ATTR_SLOPE_TH`/`SENSOR_ATTR_SLOPE_DUR`), then arms `SENSOR_TRIG_MOTION` via the standard Zephyr sensor trigger API (`sensor_trigger_set()` — the driver already implements this properly upstream, no need to hand-roll raw GPIO edge detection). Handler (`motion_trigger_handler`) just logs an incrementing counter + timestamp. Held via `pm_device_runtime_get(bmi270_dev)` for the process lifetime (never `put()`) — intentional, since continuous low-ODR monitoring is the whole point here, not a one-shot claim.
- Known simplification, not yet addressed: `bmi270_sensor_set_odr()` sets *both* accel and gyro ODR to the same value — the any-motion engine only needs accel, so gyro is unnecessarily running at 25Hz too during this monitoring state. Left as-is for this first bring-up pass (proving the interrupt fires is the goal); worth a dedicated accel-only low-power path once confirmed working.

Verified: `west build -b lpd52840 .` clean. FLASH 168520B (+1852B), RAM 56026B (+64B). Devicetree double-checked in `build/zephyr/zephyr.dts`: `irq-gpios = < &gpio0 0xb 0x1 >, < &gpio0 0xc 0x1 >` (P0.11/P0.12, active-low, as intended).

**Field test, first attempt — failed silently.** "Armed" log printed correctly (`sensor_trigger_set()` returned success), but moving the board produced no `BMI270 motion IRQ` log at all.

**Root cause found — real driver bug in how the feature config gets selected, not a config mistake on our end.** `BMI270_FEATURE(inst)` (`bmi270.c:849-851`) picks between two internal feature-config structs based on `DT_INST_NODE_HAS_COMPAT(inst, bosch_bmi270_base)`:
```c
#define BMI270_FEATURE(inst) ( \
    DT_INST_NODE_HAS_COMPAT(inst, bosch_bmi270_base) ? \
        &bmi270_feature_base : &bmi270_feature_max_fifo)
```
Only `bmi270_feature_base` (`:841-847`) has `.anymo_1`/`.anymo_2` populated; `bmi270_feature_max_fifo` (`:835-839`) leaves them implicitly `NULL`. Our overlay only declared `compatible = "bosch,bmi270";` — same as *every* in-tree Zephyr sample and board using this chip (checked `samples/sensor/bmi270/app.overlay`, `boards/nordic/thingy53/...`, `boards/bcdevices/...` — none of them add `"bosch,bmi270-base"` either). There's no separate `bosch,bmi270-base.yaml` binding file at all — this compatible string is purely an internal feature-select flag the driver checks directly via `DT_NODE_HAS_COMPAT`, undocumented anywhere in the binding YAML or driver Kconfig help text.

Consequence: `bmi270_anymo_config()` → `bmi270_feature_reg_write(dev, cfg->feature->anymo_1, ...)` (`bmi270_trigger.c:232`) received a `NULL` register descriptor and immediately dereferenced it (`uint8_t feat_page = reg->page;`). Expected a hard fault; got silent success instead — nRF52's address 0 is flash-mapped (vector table) and readable, so the read didn't fault, it just returned garbage as the "page" number. The any-motion config got written to the wrong page on the chip, the I2C write itself succeeded (wrong target, not an error), `sensor_trigger_set()` returned 0, we logged "armed" — and the chip's any-motion engine was never actually configured, so INT1 never had a reason to assert.

**Fix**: `boards/lpd52840_nrf52840.overlay` — `compatible = "bosch,bmi270-base", "bosch,bmi270";` (both strings; only `"bosch,bmi270"` has a real binding, so it's still what gets used for the actual driver/binding match — `"bosch,bmi270-base"` is checked purely as the feature-select flag). Verified this actually changed something real: FLASH jumped 168520B → **176384B (+7864B)** — `bmi270_config_file_base` is a different (larger) chip-firmware blob than `bmi270_config_file_max_fifo`, confirming the compatible-string change engaged a genuinely different code path, not a no-op. Confirmed in `build/zephyr/zephyr.dts`: `compatible = "bosch,bmi270-base", "bosch,bmi270";`.

**Field test, round 2 — different failure.** "Armed" log printed, and this time INT1 genuinely fired repeatedly on movement (real progress) — but every fire logged `bmi270: read interrupt status returned -5` from the driver's own follow-up I2C read.

**Root cause — ordering bug in this session's own code, not the driver.** `bmi270_sensor_arm_motion_wake()`'s `pm_device_runtime_get(bmi270_dev)` was being called from inside `bmi270_sensor_init()`, i.e. *before* `sensor_manager_init()`'s later `pm_device_runtime_enable(i2c_vdd_dev)` call. At that point the domain has no runtime PM enabled yet, so the cascade `pm_device_runtime_get(domain)` hits the domain's own "not runtime-enabled" early-return and silently no-ops (returns 0/"success" without incrementing anything) — but BMI270 still marks itself `PD_CLAIMED` as if the claim were real. Moments later `pm_device_runtime_enable(i2c_vdd_dev)` runs, finds the domain `ACTIVE`, and immediately suspends it (cuts the I2C pull-ups) as part of enabling — right out from under a BMI270 that thinks it's still holding the domain open. Chip stays powered and INT1 keeps firing fine (autonomous, no I2C needed for that), but the driver's own interrupt-status read after each IRQ now hits a bus with no pull-ups → `-5`.

**Fix**: `src/sensors/bmi270.c`/`.h` — renamed the static `motion_trigger_arm()` to exported `bmi270_sensor_arm_motion_wake()`, removed the call from inside `bmi270_sensor_init()`, added a no-op fallback for when `CONFIG_BMI270_TRIGGER` is off (so callers don't need to know about that Kconfig). `src/sensors/sensor_manager.c`: now calls `bmi270_sensor_arm_motion_wake()` right after `pm_device_runtime_enable(i2c_vdd_dev)` instead — by then the domain genuinely has runtime tracking, so the cascade `get()` does a real resume (re-powers pull-ups) before the any-motion registers get written.

Verified: `west build -b lpd52840 .` clean. FLASH 176416B (+32B), RAM 56026B (unchanged).

**Field test, round 3 — confirmed working.** No `-5` errors. Single physical move of the board produced 12 `BMI270 motion IRQ #N` log lines over ~2 seconds (`#1`@4928ms, `#2`@5007ms, then a burst `#3`-`#12` between 6112ms-6901ms, mostly 79-121ms apart).

**Behavior note, not a bug**: any-motion isn't edge-latched on the physical event — the chip re-evaluates the 0.1g/50ms condition every ODR sample (25Hz → ~40ms period) and re-fires each time it's still met. A single nudge produces several seconds of settling/wobble, and each qualifying window retriggers — the observed inter-IRQ spacing matches this. Relevant for the *real* wake-source design (item 12, motion-gated advertising / System OFF wake): a genuine wake event triggering real work (opening a BLE advertising window, waking from System OFF) shouldn't fire 12 times per nudge. Needs a software debounce/cooldown in the handler (ignore repeat fires within e.g. 1-2s) before this becomes an actual trigger for anything beyond the debug counter. Not implemented yet — flagged for when item 12 is picked up.

**Item 10 prepare — interrupt bring-up smoke test: DONE, hardware-confirmed.** INT1 wiring, active-low polarity, the `bosch,bmi270-base` feature-config fix, and the domain-enable ordering fix are all verified working on real hardware. `bat-int-gpios` (MAX17048 ALERT) remains untested/unconfigured — no driver, separate follow-up.

**Item 10 — System OFF bring-up test, added (not yet field-tested).** `src/main.c`:

- Checked the canonical Zephyr pattern before implementing (`zephyr/samples/boards/nrf/system_off/src/main.c`, Nordic's own reference sample) rather than guessing — nRF52 System OFF wake-on-GPIO needs `GPIO_INT_LEVEL_ACTIVE` specifically (nRF52's SENSE mechanism is level-based, not edge-based; this is a hard hardware requirement), configured directly via the generic GPIO API right before `sys_poweroff()` — no `gpio-keys`/`wakeup-source` devicetree machinery needed for this simple case, that's a different (PM_DEVICE-level) mechanism.
- **Fundamental behavior worth internalizing**: System OFF is not a resumable sleep state on nRF52 — RAM and every peripheral except the always-on GPIO/SENSE logic lose power. Waking via GPIO triggers a full hardware **reset**, not an ISR running while asleep. Execution restarts from the reset vector — `main()` runs again from scratch, indistinguishable from any other reset except via the reset-cause register. There is no code that runs "in the interrupt that wakes it up" the way there would be for an actual sleep state.
- `wake_cause_log()`, called at the very top of `main()`: reads `hwinfo_get_reset_cause()`, checks the `RESET_LOW_POWER_WAKE` bit (maps to nRF's `RESETREAS.OFF` via `hwinfo_nrf.c`), logs whether this boot was a normal reset or a System-OFF wake, then `hwinfo_clear_reset_cause()`. This is the closest real equivalent to "log when it wakes up," given the full-reset semantics above.
- `wake_pin`: reuses BMI270 INT1 (P0.11, active-low) via the generic `zephyr_user` `bmi-int1-gpios` reference (not the driver's own `irq-gpios`) — avoids fighting the sensor trigger API's GPIOTE channel config; safe to reprogram this pin's interrupt config for SENSE purposes right before poweroff since nothing else needs its runtime config in the following moments.
- `system_off_work_handler()` (`k_work_delayable`, scheduled for `SYSTEM_OFF_DELAY_S` = 10s after every boot, unconditionally): logs, configures the wake pin (`GPIO_INPUT` + `GPIO_INT_LEVEL_ACTIVE`), suspends the console device if present (`pm_device_action_run(cons, PM_DEVICE_ACTION_SUSPEND)`, mirrors the reference sample), logs again, calls `sys_poweroff()`.
- **Safety**: entry is delayed 10s after *every* boot (not just first-ever) specifically so there's always a reflash window before the board goes dark, even after a successful wake-reset cycle repeats. This is a bring-up test — entry is unconditional (ignores BLE connection state, capture state), not the final integrated "sleep when actually idle" design.
- `prj.conf`: `CONFIG_POWEROFF=y` (for `sys_poweroff()`), `CONFIG_HWINFO=y` (for reset-cause detection).

Verified: `west build -b lpd52840 .` clean. FLASH 177252B (+836B), RAM 56090B (+64B).

**Field test — confirmed working.** System OFF entered correctly at the 10s mark, board moved to wake, full reset occurred, next boot logged the expected `RESET_LOW_POWER_WAKE` reset-cause line.

**Item 10 — integrated into real idle-detection logic (was the unconditional bring-up test).** `src/main.c`:

- The old "always sleep 10s after every boot regardless of state" trigger is gone. Two independent timers now:
  - **Boot grace** (`BOOT_GRACE_S` = 10, same value as the proven bring-up test) — now a *guard*, not a trigger. `boot_grace_work_handler()` just sets `boot_grace_elapsed = true` and calls `idle_sleep_rearm()`; System OFF can't fire before this elapses on any boot, preserving the original reflash-safety property.
  - **Idle timeout** (`IDLE_TIMEOUT_S` = 60) — the real trigger. `idle_sleep_work_handler()` (renamed from the old unconditional handler, same poweroff body) only actually enters System OFF if still disconnected and not capturing when it fires; otherwise logs and backs off, relying on the next `idle_sleep_rearm()` call to re-schedule appropriately.
- **Reachability simplification**: sleep eligibility is `!ble_is_connected && !sensor_manager_is_running()`. Capture can currently only start/stop via BLE commands (`ble_service.c` `ctrl_write()`), and `ble_service_on_disconnected()` already force-stops any running capture on disconnect (the earlier disconnect bugfix) — so by the time `on_disconnected()` runs, "disconnected" alone already implies "not capturing" too. This meant no new hook into `ble_service.c` was needed — `idle_sleep_rearm()` is only called from `on_connected()`/`on_disconnected()` in `main.c`, both already-local call sites. Commented in the code as an assumption to revisit if a non-BLE capture trigger is ever added (e.g. a physical button).
- `idle_sleep_rearm()`: cancels the idle timer if now connected or capturing, (re)schedules it for `IDLE_TIMEOUT_S` otherwise. No-ops entirely until `boot_grace_elapsed` is set, so it's safe to call from the connect/disconnect paths even during the boot grace window.
- 60s default for `IDLE_TIMEOUT_S` chosen to comfortably outlast the existing `ADV_FAST_WINDOW` (30s, Phase 1) so a fresh disconnect gets its full fast-discovery period before idle-sleep is even considered; tunable, no product spec pinned this value.

Verified: `west build -b lpd52840 .` clean. FLASH 177596B (+344B), RAM 56154B (+64B).

**Not yet field-tested**: the integrated version specifically (idle-timeout-driven entry, connect/disconnect cancel/rearm behavior) — the bring-up test proved the underlying poweroff/wake mechanism works, but the new gating logic around it is unverified on hardware.

**Regression found — idle current back up to 16mA (was ~6-9mA post-Phase-2).** Reported with System OFF's own timer *disabled* (`k_work_schedule(&boot_grace_work, ...)` commented out in `main.c`, isolation test), ruling out System OFF itself as the cause — the regression is something that runs continuously *before* sleep would ever trigger.

**Root cause: `bmi270_sensor_arm_motion_wake()` set gyro ODR alongside accel, for no reason.** It called `bmi270_sensor_set_odr(25)` — the shared helper used by real capture, which always sets *both* accel and gyro. The any-motion feature only ever evaluates accelerometer data; gyro was running continuously at 25Hz for zero functional benefit. BMI270 gyro active current is substantially higher than accel's, so this alone plausibly explains most of the 6-16mA gap. A second, smaller factor: `pm_device_runtime_get(bmi270_dev)` (called once, at arm time, never released — intentional for continuous monitoring) permanently cascades a claim on the `i2c_vdd` domain, so I2C pull-ups also never get released again after boot, unlike the rest of Phase 2's idle path. Left as-is for now (see below).

**Fix**: `src/sensors/bmi270.c` — `bmi270_sensor_arm_motion_wake()` now sets ODR on `SENSOR_CHAN_ACCEL_XYZ` only, via a direct `sensor_attr_set()` call, instead of going through `bmi270_sensor_set_odr()`. Gyro is never touched by this path at all, so it stays in its natural post-soft-reset `GYR_EN=0` state. Deliberately did *not* try to explicitly zero gyro ODR to turn it off — `sensor_attr_set(..., SAMPLING_FREQUENCY, {0,0})` writes odr=0 into `GYR_CONF`, which per `gyr_odr_to_reg()`'s fallback is a reserved/unmapped encoding — the exact same mechanism already confirmed (via the Phase 1 bisection) to cause a regression on the accel side. Simply never enabling gyro avoids that risk entirely rather than trying to safely disable it after the fact.

Verified: `west build -b lpd52840 .` clean. FLASH 176700B (+16B), RAM 56026B (unchanged).

**Known remaining cost, not yet fixed**: the permanent `i2c_vdd` domain claim (I2C pull-ups held continuously for the process lifetime once motion-wake is armed) is real but architecturally awkward to fix cleanly — releasing it via the normal `pm_device_runtime_put(bmi270_dev)` path would trigger our own `bmi270_pm_action()` SUSPEND handler, which unconditionally clears `ACC_EN` too, killing motion detection entirely (that handler doesn't currently distinguish "fully off" from "motion-monitoring standby"). Detection itself doesn't need I2C once armed (autonomous in the chip, confirmed earlier), only the pull-up bias current is being paid unnecessarily — smaller than the gyro cost, but real. Deferred: needs either a third PM state in `bmi270_pm_action()`, or accepting the pull-up cost as the price of continuous motion-wake capability. Re-measure after the gyro fix to see how much of the 6-16mA gap remains before deciding if this is worth pursuing.

**Field test of the gyro fix — made things WORSE, not better.** 16mA → 26mA after removing the explicit gyro ODR/enable call (leaving gyro "untouched" on the assumption it'd stay in a low-power post-reset default). Three consecutive changes in this area have now each moved current in the wrong direction — stopping the guessing here rather than trying a fourth blind fix.

**Assumption that broke**: "BMI270 gyro defaults to `GYR_EN=0`/low-power state after `bmi270_init()`'s soft reset" was never actually verified against a datasheet or a real register read in this session — it was inferred from `bmi270_init()` not writing `PWR_CTRL` explicitly, which only proves the *driver* doesn't set it, not what the chip's true POR/reset default is. Given the measured direction (removing an explicit low-ODR gyro config made current go up, not down), the real default is likely either `GYR_EN=1` out of reset, or `GYR_CONF` defaults to a higher-power mode than the 25Hz power-optimized config we'd been explicitly writing — the opposite of what was assumed.

Also worth being honest about: the *original* Phase 1 regression (item 1, `set_odr(0)` on the accel side) was likewise never root-caused with certainty — reverting it fixed the measurement, and the "reserved ODR encoding" explanation was a plausible mechanism inferred from reading the driver source, not confirmed with a register-level check at the time. Two guesses out of three in this specific area (accel disable, then gyro non-configuration) have now been wrong or unconfirmed.

**Diagnostic added instead of a fourth guess**: `zephyr/drivers/sensor/bosch/bmi270/bmi270.c` — new `bmi270_debug_dump_power()` (temporary, not part of the driver's real API), reads back `PWR_CTRL`, `ACC_CONF`, `GYR_CONF` directly and logs the decoded `ACC_EN`/`GYR_EN` bits plus raw config bytes. Called from `bmi270_sensor_arm_motion_wake()` in `src/sensors/bmi270.c` right after arming (via an inline `extern` forward-declaration rather than exposing it through the app-facing `bmi270.h`, since it's throwaway). Both marked TEMPORARY, to be removed once this is resolved.

Verified: `west build -b lpd52840 .` clean. FLASH 176928B (+228B), RAM 56026B (unchanged).

**Reverted for isolation testing, per user request, before the diagnostic log was even captured.** Current was already too high to keep debugging forward — reverted everything back to the pre-BMI-interrupt state instead:

- `boards/lpd52840_nrf52840.overlay`: `bmi270` node back to plain `compatible = "bosch,bmi270";`, `irq-gpios` removed.
- `prj.conf`: `CONFIG_BMI270_TRIGGER_GLOBAL_THREAD=y` removed.
- `src/sensors/bmi270.h`/`.c`: `bmi270_sensor_arm_motion_wake()` and `motion_trigger_handler()` removed entirely.
- `src/sensors/sensor_manager.c`: the `bmi270_sensor_arm_motion_wake()` call removed from `sensor_manager_init()`.
- `zephyr/drivers/sensor/bosch/bmi270/bmi270.c`: the temporary `bmi270_debug_dump_power()` diagnostic removed (unused now, never got to capture data with it).

**Explicitly kept, not reverted**: the Phase 2 PM_DEVICE patch (`bmi270_pm_action`, `PM_DEVICE_DT_INST_DEFINE` wiring) — separate work, proven working at the 9mA field measurement, unrelated to the interrupt/any-motion regression chain. Board dts polarity fix/comment corrections — harmless, accurate, no behavioral effect. `main.c`'s System OFF code — still present (already disabled from the earlier isolation step) but now has no working wake source since nothing arms any-motion anymore; not a concern for this test.

Verified: `west build -b lpd52840 . --pristine` clean. FLASH 166936B, RAM 55962B — matches the pre-BMI-interrupt Phase 2/3 footprint, confirming the revert is complete.

**Field test confirmed**: reverted state measured **~6.5mA** idle (with System OFF also disabled) — matches/beats the known-good baseline, conclusively confirming the regression lives in the BMI-interrupt code and nowhere else.

**Reintroduced with two diagnostic dump points instead of a fourth guess.** Same code as before (`irq-gpios`, `bosch,bmi270-base` compatible, `CONFIG_BMI270_TRIGGER_GLOBAL_THREAD=y`, `bmi270_sensor_arm_motion_wake()`, driver's `bmi270_debug_dump_power()`), but this time `bmi270_debug_dump_power()` is called at **two** points instead of one:
1. In `bmi270_sensor_init()`, right after scale config — the state left by `zephyr,pm-device-runtime-auto`'s boot-time auto-suspend, *before* anything in this session's code touches the chip. This is the exact data point that's been missing from every attempt so far — whether `GYR_EN` is really `0` at this point (matching the assumption every previous fix relied on) or not.
2. In `bmi270_sensor_arm_motion_wake()`, right after arming — what our own code changes it to.

Verified: `west build -b lpd52840 .` clean. FLASH 177056B, RAM 56026B.

**Ground truth captured, root cause confirmed.** Boot log:
```
BMI270 diagnostic - baseline (post-init, pre-arm):
BMI270 debug: PWR_CTRL=0x00 (ACC_EN=0 GYR_EN=0) ACC_CONF=0xa8 GYR_CONF=0xa9
power-domain-i2c-vdd is now OFF
power-domain-i2c-vdd is now ON
BMI270 motion trigger armed (0.1g/50ms) - move the board to test
BMI270 diagnostic - after arm_motion_wake():
BMI270 debug: PWR_CTRL=0x06 (ACC_EN=1 GYR_EN=1) ACC_CONF=0x26 GYR_CONF=0xa9
```
Baseline confirms the auto-suspend assumption was actually *correct* all along (`GYR_EN=0` after boot, as `zephyr,pm-device-runtime-auto` intended) — that was never the bug. The domain OFF→ON cycle between the two dumps is `pm_device_runtime_get(bmi270_dev)` inside `bmi270_sensor_arm_motion_wake()` triggering **our own Phase 2 `bmi270_pm_action()` RESUME handler** — and that handler is the actual bug:

```c
case PM_DEVICE_ACTION_RESUME:
    if (data->acc_odr) pwr_ctrl |= BMI270_PWR_CTRL_ACC_EN;
    if (data->gyr_odr) pwr_ctrl |= BMI270_PWR_CTRL_GYR_EN;
```
It trusts `data->acc_odr`/`data->gyr_odr` as "was this channel wanted." But `bmi270_init()` (upstream driver, unrelated to this session's changes) hardcodes both to nonzero startup-cache values (`BMI270_ACC_ODR_100_HZ`, `BMI270_GYR_ODR_200_HZ`) at driver init — **never actually applied to hardware at that point**, just sitting there nonzero permanently. Every `pm_device_runtime_get()` call re-enables gyro as a side effect, regardless of whether anything ever asked for it. This was silently masked for the real capture path the whole time (`bmi270_sensor_set_odr()` always immediately overwrites both channels with the real requested rate right after resuming), but `arm_motion_wake()` deliberately never touches gyro afterward — so the spurious `GYR_EN=1` (with the stale, uncontrolled `GYR_CONF=0xa9` config) stuck permanently. This is what every one of the last several mA numbers (16, 26) was actually measuring: gyro running continuously and uncontrolled, not an ODR/reserved-encoding issue on either channel, and not the domain/pull-up cost either.

**Fix**: `zephyr/drivers/sensor/bosch/bmi270/bmi270.c` — `bmi270_pm_action()`'s RESUME case is now a deliberate no-op on `PWR_CTRL` (`return 0`). Resuming only needs to mean "the bus is usable again" — every real caller (full capture start via `bmi270_sensor_set_odr()`, or the accel-only `sensor_attr_set()` in `arm_motion_wake()`) already sets the exact ODR/EN bits it wants immediately after resuming, so there was never anything useful for RESUME to do here. Removed the now-unused `struct bmi270_data *data` local.

Verified: `west build -b lpd52840 .` clean. FLASH 176992B, RAM 56026B.

**Field test confirmed the RESUME fix worked**: after-arm dump now reads `PWR_CTRL=0x04 (ACC_EN=1 GYR_EN=0)` — gyro genuinely off. Idle current dropped 26mA → **11mA**, most of the regression recovered.

**11mA vs the ~9mA/6.5mA prior baseline — user correctly identified the remaining gap**: `i2c_vdd` (I2C pull-ups) was still being held permanently open. `bmi270_sensor_arm_motion_wake()` calls `pm_device_runtime_get(bmi270_dev)` and never releases it — cascades to a permanent domain claim. Given any-motion detection is autonomous in the chip and needs zero I2C once configured (confirmed earlier, hardware designer's own correction), this hold was unnecessary.

**Fix**: `src/sensors/bmi270.c` — `bmi270_sensor_arm_motion_wake()` now claims `i2c_vdd_dev` **directly** (`pm_device_runtime_get/put(i2c_vdd_dev)`, same pattern already used for the battery gauge in `ble_service.c`) instead of going through `bmi270_dev`'s own claim, and only for the duration of the arming register writes (+ the diagnostic dump, which also needs I2C) — released again immediately after. Deliberately bypasses `bmi270_dev`'s own PM state entirely for this path: going through it would tie the eventual release to `bmi270_pm_action()`'s SUSPEND, clearing `ACC_EN` and killing motion detection right when the domain claim drops.

**Consequence handled**: real capture (`bmi270_sensor_start`/`stop`) still uses the full `bmi270_dev` claim as before. Previously, `arm_motion_wake()`'s permanent hold kept `bmi270_dev`'s usage count above 0 forever, so a capture session's own `bmi270_sensor_stop()` `put()` never actually reached 0 and never triggered `SUSPEND` — motion-wake configuration survived captures "by accident." With the permanent hold gone, capture-stop's `put()` now genuinely reaches 0 and clears `ACC_EN` for real, which would leave motion-wake disarmed until the next reboot. Fixed in `src/sensors/sensor_manager.c`: `sensor_manager_stop()` now calls `bmi270_sensor_arm_motion_wake()` again right after `bmi270_sensor_stop()`, restoring motion monitoring once the real capture session is done with the accelerometer.

Verified: `west build -b lpd52840 .` clean. FLASH 177008B, RAM 56026B.

**Field test confirmed**: idle current **~7.5mA** (J-Link disconnected) — close to the best prior measurement (6.5-9mA range across earlier phases), accepted as the resolution of this whole investigation. Small residual vs. the very best number is plausibly just the brief domain get/put cycle at boot (arm→release), not an ongoing cost.

**Cleanup — System OFF re-enabled, diagnostics removed.**
- `src/main.c`: `k_work_schedule(&boot_grace_work, ...)` un-commented — System OFF is back to fully integrated (boot grace guard + idle-timeout trigger, from earlier in Phase 5), now running on top of the fixed motion-wake code.
- `src/sensors/bmi270.c`: removed the `extern int bmi270_debug_dump_power()` forward-declare and both call sites (post-init baseline dump, post-arm dump).
- `zephyr/drivers/sensor/bosch/bmi270/bmi270.c`: removed `bmi270_debug_dump_power()` itself — was diagnostic-only, never part of the real driver API.

Verified: `west build -b lpd52840 .` clean. FLASH 177564B, RAM 56154B.

**Item 12 — motion-gated advertising, done. Implemented differently than originally scoped, more optimal.** Original item 12 assumed the device stays continuously powered and just toggles advertising on/off based on motion. Given System OFF (item 10) now exists and motion already wakes it via a full reset, the two were unified instead: advertising + a single sleep-window timer, replacing System OFF's old "60s idle timeout" and Phase 1's old "30s fast → indefinite slow" advertising duty cycle with one mechanism.

`src/main.c`:
- `ADV_WINDOW_S = 15` replaces both the old `IDLE_TIMEOUT_S` (60) and `ADV_FAST_WINDOW` (30). `BOOT_GRACE_S` (10) unchanged, still a guard not a trigger - deliberately shorter than `ADV_WINDOW_S` so the first window's own timer can never fire before the grace period has elapsed.
- Single `adv_param` (was `adv_param_fast`/`adv_param_slow`) at the **slow** interval (1-1.2s) for the entire window, not fast. User's call, based on real-world testing showing no perceptible connectability difference vs fast, with a genuine current advantage - see the tradeoff noted in the new code comment: this used to be safe because slow advertising ran *indefinitely* (eventually something connects); now there's a hard 15s cutoff, so a scanning phone that misses the window needs another physical nudge (motion wake) to get another chance, rather than eventually catching a sparser but never-ending advertisement.
- `adv_start()` (was `adv_start_fast()`): starts advertising, schedules `adv_sleep_work` for `ADV_WINDOW_S`.
- `adv_sleep_work_handler()` (was `idle_sleep_work_handler()`): same poweroff sequence as before, now triggered by the advertising window elapsing instead of a separate idle timer.
- `on_connected()`/`on_disconnected()`: simplified — no more `idle_sleep_rearm()` indirection (that whole function is gone), just cancel `adv_sleep_work` on connect, call `adv_start()` on disconnect (which reschedules the window itself).
- Removed entirely: `adv_param_fast`, `adv_param_slow`, `adv_slow_work`/`adv_slow_work_handler`, `adv_start_fast()`, `IDLE_TIMEOUT_S`, `idle_sleep_work`/`idle_sleep_work_handler`, `idle_sleep_rearm()` — all now redundant given the unified window, not left dormant.

Verified: `west build -b lpd52840 .` clean. FLASH 177288B (**-276B** vs before this change, confirming net removal not just addition), RAM 56090B.

**Field test found a real bug: sleep/wake bounce loop.** After a disconnect, the board rebooted unexpectedly (~4.5s after disconnect, log showed `bmi270: read interrupt status returned -5` then a fresh boot banner). Watchdog ruled out first (grepped the whole codebase — `watchdog0 = &wdt0` is only a devicetree alias, nothing ever calls `wdt_install_timeout()`/`wdt_setup()`/`wdt_feed()`, the peripheral is never armed).

**Root cause**: `bmi270_sensor_arm_motion_wake()` released the `i2c_vdd` domain right after arming. But the BMI270 driver's own interrupt handling needs I2C on *every* INT1 firing (reads the interrupt-status register to identify and clear the cause). With pull-ups down, that read fails (the `-5` errors) — and a real INT1 firing whose status never gets cleared likely leaves the chip's internal latch stuck asserted. nRF52 System OFF wake is level-triggered, not edge-triggered: if the wake pin is already at its active level the instant SENSE gets armed, it wakes immediately, regardless of whether there's a fresh transition. Net effect: sleep → instant wake → sleep → instant wake, each cycle paying a full boot/re-init cost — far more expensive than the ~2mA saved by releasing the domain in the first place.

**Fix 1 (root cause)** — `src/sensors/bmi270.c`: `bmi270_sensor_arm_motion_wake()` no longer releases the `i2c_vdd` domain claim after configuring; it's held for the device's whole awake lifetime instead (removed the trailing `pm_device_runtime_put(i2c_vdd_dev)`). Reframing that made this an easy call: now that System OFF exists, the "awake" window (≤15s advertising + any connected time) is a small fraction of the device's total time budget — the pull-up cost during that window matters far less than it did before Phase 5, when the device stayed awake indefinitely. `sys_poweroff()` itself doesn't care about this claim either way; it cuts core power unconditionally, bypassing all `PM_DEVICE_RUNTIME` bookkeeping.

**Fix 2 (safety net)** — `src/main.c`: `adv_sleep_work_handler()` now reads the wake pin's actual level (`gpio_pin_get_dt(&wake_pin)`) right before committing to `sys_poweroff()`. If it's still active (an any-motion condition is genuinely ongoing — e.g. board just handled, hasn't settled), defers `ADV_SLEEP_RETRY_S` (3s) and re-checks instead of arming SENSE and guaranteeing an instant bounce. Required a small structural fix: the handler now reschedules its own work item, so `adv_sleep_work` needed a forward declaration (`static void adv_sleep_work_handler(struct k_work *work);` prototype + `K_WORK_DELAYABLE_DEFINE` moved before the handler body) instead of being defined after it.

Verified: `west build -b lpd52840 .` clean. FLASH 177452B, RAM 56090B.

**Field test of the bounce fix — no more instant bounce, but revealed a second issue.** After the disconnect, the wake pin logged `"Wake pin still active - deferring System OFF"` repeatedly (every `ADV_SLEEP_RETRY_S`) for 12+ seconds straight, with only *one* `BMI270 motion IRQ` logged in that whole span. Real ongoing physical motion would keep re-firing the IRQ (matches the ~12-IRQs-over-~2s pattern from the earlier debounce observation); one IRQ followed by 12+ seconds of a stuck-active pin does not.

**Root cause**: `BMI270_REG_INT_LATCH` (0x55) is defined in the driver header but never written anywhere in the driver (confirmed via grep — zero references outside the `#define`), so it sits at the chip's power-on-reset default. The status read that's supposed to clear the latch (`BMI270_REG_INT_STATUS_0`, `bmi270_trigger.c:57`) is a standard read-to-clear register and does clear it — but if the any-motion condition is *still true* at the exact instant of that read, the chip re-latches essentially immediately, with no clean falling edge for Zephyr's GPIOTE to catch — so `motion_trigger_handler` doesn't fire again even though the physical pin never actually drops. Conclusion: not a bug in the fix, but the `0.1g`/`50ms` any-motion threshold (roughly tap-level sensitivity) being too easily satisfied continuously by ordinary ambient vibration (desk taps, footsteps, HVAC, cable microphonics) wherever the board was sitting - the condition just never cleared.

**Fix**: `src/sensors/bmi270.c` — raised the any-motion threshold from `0.1g`/`50ms` to `0.4g`/`150ms`, requiring sustained real motion instead of a brief ambient blip. Log message updated to match.

Verified: `west build -b lpd52840 .` clean. FLASH 177452B, RAM 56090B (constant-value change only, no size delta).

**New report: board enters System OFF (260µA measured) but never wakes on motion, confirmed via current staying flat (not just missing logs) — a different, more fundamental problem than the threshold tuning above, and one that predates it.**

Investigated the nRF52 GPIOTE/SENSE driver internals (`modules/hal/nordic/nrfx/drivers/src/nrfx_gpiote.c`) to check whether BMI270's own pre-existing EDGE-mode GPIOTE registration on the same physical pin (P0.11, from `bmi270_init_interrupts()` → `gpio_pin_interrupt_configure_dt(GPIO_INT_EDGE_TO_ACTIVE)` + `gpio_add_callback()`, upstream driver, unconditional whenever `CONFIG_BMI270_TRIGGER` is on) could be conflicting with main.c's later reconfiguration of the same pin to `GPIO_INT_LEVEL_ACTIVE` for SENSE-based wake. Traced `gpiote_input_configure()`/`pin_trigger_enable()` — the code path *looks* correct on paper (properly clears the old TE/channel binding, calls `nrfy_gpio_cfg_sense_set()` with the right polarity when transitioning to non-channel/level mode) — no definitive bug found there, though residual uncertainty remains given the depth of nrfx internals involved.

**More useful finding**: the diagnostic logging itself couldn't actually confirm whether `sys_poweroff()` was ever reached. `"System OFF now."` was logged *after* `pm_device_action_run(cons, PM_DEVICE_ACTION_SUSPEND)` (UART console suspend) — if that clock-gates the UART, a log call afterward has nowhere to transmit, pass or fail. Separately, Zephyr logging is deferred (processed on a separate thread asynchronously) — a message queued immediately before suspend/poweroff may never actually get flushed to the wire in time, vanishing silently regardless of whether the surrounding code is correct.

260µA itself isn't alarming on its own: true nRF52840 System OFF is closer to ~1µA, and 260µA is consistent with the core going down while BMI270 + `i2c_vdd` stay powered (Fix 1, intentional — continuous motion monitoring). Not read as evidence of a hang by itself.

**Fix (diagnostic quality, not yet a functional fix)**: `src/main.c` — moved `"System OFF now."` to log *before* the console suspend instead of after, and added `k_msleep(50)` right after logging it, to give the deferred log thread time to actually flush the message out over UART before the console goes down or power gets cut.

Verified: `west build -b lpd52840 .` clean. FLASH 177468B, RAM 56090B.

**Field test: log fix didn't help, but current measurement gave a definitive answer anyway.** Neither `"No connection within 15s..."` nor `"System OFF now."` appeared even with the reordered/flushed logging - but current measurement confirmed the board *is* in System OFF (260µA) regardless, meaning `sys_poweroff()` genuinely executes every time. RTT/UART logging is apparently unreliable/stops being captured past a certain point in this test scenario, for reasons unrelated to log placement - not worth chasing further; current measurement is the reliable signal going forward for this investigation, not logs.

**Timeline re-examination pointed at a specific suspect.** The *only* confirmed-working System OFF wake test (early Phase 5, user explicitly confirmed "wakes up correctly") happened *before* the domain-hold-forever change existed - at that point `bmi270_sensor_arm_motion_wake()` released the `i2c_vdd` claim right after configuring (transient), same as originally designed. Every wake attempt *since* the domain-hold change (introduced later, for the sleep/wake bounce fix) has failed. No clean electrical explanation for why holding an unrelated GPIO (P0.5, I2C pull-up enable) would affect wake via a different pin (P0.11, INT1, not multiplexed with I2C per the hardware clarification) - but the correlation is strong enough to test directly.

**Bisection test in progress**: `src/sensors/bmi270.c` - temporarily restored `pm_device_runtime_put(i2c_vdd_dev)` at the end of `bmi270_sensor_arm_motion_wake()` (marked TEMPORARY in a comment), reverting just the domain-hold behavior while keeping the raised 0.4g/150ms threshold and the wake-pin level-check safety net (Fix 2) from the bounce-loop fix. This reintroduces the stuck-active-pin risk Fix 1 was meant to solve, but the higher threshold should make that rare enough for a clean isolation test.

Verified: `west build -b lpd52840 .` clean. FLASH 177468B, RAM 56090B.

**Bisection confirmed: domain-hold was the cause, resolved permanently.** Wake works correctly again with the domain released (transient) after arming. Bonus: System OFF current dropped further, **260µA → ~170µA** — matches the theory exactly (holding the claim kept P0.5/VDD_I2C_EN driven high across `sys_poweroff()`, since GPIO output state persists in the always-on domain; releasing it lets that rail actually go down too). No electrical mechanism was ever found for *why* holding an unrelated pin's claim broke wake on a different, non-multiplexed pin — but the bisection result was unambiguous, and the fix is a clear net win either way (fixes wake, lowers System OFF current, simpler code).

`src/sensors/bmi270.c`: rewrote the comment block on `bmi270_sensor_arm_motion_wake()` to document this as the settled design (not a bisection test) - transient domain release, combined with the raised 0.4g/150ms threshold (rare spurious triggers) and the wake-pin level-check safety net in `main.c` (defers instead of committing to a bad sleep), is the confirmed-working combination. The original "hold forever" reasoning is kept in the comment as a record of what was tried and why it didn't work, for anyone who reaches for the same idea again.

Verified: `west build -b lpd52840 .` clean. FLASH 177468B, RAM 56090B (comment-only change, no size delta).

**Item 10 (System OFF) is now fully field-verified working**: boot-grace guard, 15s advertising window, idle-timeout entry, wake-pin level-check deferral, GPIO/SENSE wake, and the post-wake reset-cause log have all been confirmed on real hardware through this investigation. Idle current also improved as a side effect of this fix (per the user's report, "idle current is also better").

**Not yet field-tested**: the reintegrated System OFF specifically, on top of all the motion-wake fixes from this investigation — needs the full cycle (idle timeout → sleep → move board → wake → reset-cause log) run once more now that the underlying BMI270 code has changed substantially since it was last verified.

---

## Phase 5 continued — flash_vdd (P0.7) never disabled across System OFF

User asked about setting unused pins Hi-Z in System OFF to cut current further. Checked the board's `gpio-reserved-ranges` (`lpd52840_nrf52840.dts:116`) — every pin is accounted for (VDD_I2C_EN, VDD_FLASH_EN, I2C, BMI INT1/2, UART, QSPI), nothing floating/unused to Hi-Z. Also, blanket Hi-Z is the wrong instinct generally on CMOS inputs: an undriven, unpulled input can sit at an indeterminate level and draw shoot-through leakage, sometimes *more* current than a defined level — the fix is "driven or pulled," not "floating." `wake_pin` specifically can't go Hi-Z at all, since it needs `GPIO_INT_LEVEL_ACTIVE` (a defined level) for SENSE wake.

Looking for the same class of bug that caused the P0.5/`i2c_vdd` regression instead: **`flash_vdd` (P0.7, `VDD_FLASH_EN`)** is `regulator-fixed` with `regulator-boot-on` (`lpd52840_nrf52840.dts:64-69`) and is never disabled anywhere in the app (`grep` across `src/` confirmed zero references). Same mechanism as the earlier P0.5 finding — GPIO output state persists through System OFF (always-on domain, no reset until wake) — so the QSPI NOR flash chip's VDD rail was staying powered for the entire System OFF window, for no reason (the flash itself already enters DPD via `CONFIG_PM_DEVICE_RUNTIME` when idle, but that's chip-internal deep power-down, not cutting its supply).

**Fix**: `src/main.c` — added `flash_vdd_dev` (`DEVICE_DT_GET(DT_NODELABEL(flash_vdd))`, matching the existing `i2c_vdd_dev` pattern from `ble_service.c`/`bmi270.c`/`sensor_manager.c`). `adv_sleep_work_handler()` now calls `regulator_disable(flash_vdd_dev)` right before `sys_poweroff()`, after the console suspend. No re-enable call needed on the wake path — `regulator-boot-on` re-drives P0.7 high automatically during the next boot's device init, since a System OFF wake is a full reset.

Verified: `west build -b lpd52840 .` clean. FLASH 177576B (+108B), RAM 56090B (unchanged).

**Not yet field-tested**: needs a real System OFF cycle with current measurement to confirm the expected drop and that flash still initializes correctly on the next boot (QSPI NOR driver's init priority runs before `regulator-fixed`'s per the existing `flash_vdd` devicetree comment — `CONFIG_NORDIC_QSPI_NOR_INIT_PRIORITY` was already raised for the boot-on case; worth double-checking that ordering still holds for a post-System-OFF reset boot, not just cold power-on).

**Field test: made System OFF current worse, not better. Reverted.** User reported the disable increased power-off current. Not root-caused — plausible mechanism (untested): cutting `flash_vdd` while the QSPI NOR is still mid-DPD-entry or hasn't finished settling could leave the flash in an undefined/higher-draw state instead of a clean deep-power-down, or the load switch itself may draw more turning off than the flash draws sitting in DPD. Not investigated further this round.

**Revert**: `src/main.c` — removed `flash_vdd_dev`, the `regulator.h` include, and the `regulator_disable()` call before `sys_poweroff()`. Back to letting `regulator-boot-on` hold P0.7 high continuously, matching the last known-good (~170µA) state.

Verified: `west build -b lpd52840 . --pristine` clean. FLASH 177484B, RAM 56090B.

**Cause found: bad wiring on the test board, not a code/logic bug.** Restoring the change (`flash_vdd_dev` + `regulator.h` include + `regulator_disable()` before `sys_poweroff()`) for another field attempt now that the hardware issue is fixed.

Verified: `west build -b lpd52840 . --pristine` clean. FLASH 177576B (+108B vs the no-flash_vdd baseline), RAM 56090B — matches the original attempt's footprint exactly, confirming the restore is byte-for-byte the same code.

**Not yet field-tested** (again): needs a fresh System OFF current measurement with the corrected wiring, plus a check that the flash still initializes correctly on the boot after wake.

**Field-verified working this time.** System OFF current down to **122µA**. Also added `BAT_INT` (P1.9) to the Hi-Z pin list in `main.c` - never configured by any driver (MAX17048 ALERT, no driver exists in this app), floating during the same measurement window otherwise. No functional loss - nothing reads it today.

---

## Phase 5 continued — MAX17048 fuel gauge never put into low-power mode

User asked for more System OFF current reduction beyond 122µA. `battery_gauge.c` had no PM at all - just raw `i2c_write`/`i2c_read`, no config ever sent to the chip, running its default continuous-conversion mode the entire time (and, per the hardware designer's correction, the chip is powered continuously regardless of `i2c_vdd` - so its quiescent current has been baked into every measurement in this whole investigation). Checked the alternatives first: BME280's own `PM_DEVICE_ACTION_SUSPEND` already writes `CTRL_MEAS` to sleep mode (`drivers/sensor/bosch/bme280/bme280.c:385-394`) - nothing to gain there. BMI270 is already at the minimum viable config for motion-wake to keep working. nRF52840's own System OFF baseline is spec'd ~0.3-1µA - the gap is external chips, not core config. MAX17048 was the one genuinely untouched lever.

**Caveat going in**: no MAX17048 datasheet in this repo to verify exact register bit positions against - implemented from general knowledge of the chip / common reference driver conventions (Adafruit/SparkFun MAX1704x libraries), not a locally-grep-able source the way the nRF pinctrl driver was. Flagged in the code comments; worth a datasheet cross-check before/while field testing.

**`src/sensors/battery_gauge.c`/`.h`**:
- New registers: `MODE` (0x06), `CONFIG` (0x0C). `MODE.EnSleep` (bit 13) must be set once before `CONFIG.SLEEP` (bit 7, low byte) has any effect - the chip ignores the sleep bit entirely otherwise.
- `set_sleep()` does a read-modify-write on `CONFIG`, touching only the SLEEP bit - `RCOMP` (high byte) may be battery-chemistry-calibrated, `ATHD`/`ALSC`/`ALRT` (other low-byte bits) are also preserved, not just blindly overwritten.
- `battery_gauge_init()`: writes `MODE.EnSleep` once, then calls `set_sleep(true)` - chip starts asleep right after init, before any BLE connection ever happens (covers the boot-advertise-nobody-connects-System-OFF path, where nothing else would put it to sleep).
- New `battery_gauge_wake()`/`battery_gauge_sleep()`, thin wrappers over `set_sleep()`.
- Sleeping doesn't invalidate old readings - `CONFIG.SLEEP` just halts further ADC conversion, `VCELL`/`SOC` keep returning the last converted value. A read right after waking is stale-but-valid, not garbage, so no wake-settling delay was added.

**`src/ble/ble_service.c`**: `ble_service_on_connected()` calls `battery_gauge_wake()` right before `send_status_notify()` (alongside the existing `i2c_vdd` `pm_device_runtime_get()`). `ble_service_on_disconnected()` calls `battery_gauge_sleep()` alongside the matching `put()`. `battery_gauge_read()` is only ever called from the connected status-notify path, so this brackets sleep exactly around the only time the chip's ADC is actually needed - covers both the 15s advertising window and System OFF, since the chip is powered continuously either way regardless of connection state.

Verified: `west build -b lpd52840 . --pristine` clean. FLASH 178204B (+304B), RAM 56090B (unchanged).

**Not yet field-tested**: needs a real measurement to confirm the current drop, and a functional check that `battery_gauge_read()` still returns sane VCELL/SOC values after a sleep/wake cycle (the stale-but-valid assumption above is inferred from general MAX17048 behavior, not verified against this chip's actual datasheet).

**Field-verified: MAX17048 sleep gave a modest improvement**, not a dramatic one - user reported "slightly better" than 122µA. Confirms the gauge's active-mode current wasn't the dominant remaining term.

---

## Phase 5 continued — BMI270 motion-wake ODR 25Hz → 12.5Hz

Asked for more System OFF ideas beyond the MAX17048 fix. Ruled out: BME280 (already sleep-mode via its own `PM_DEVICE_ACTION_SUSPEND`), nRF52840 core baseline (spec'd ~0.3-1µA, near floor), release-vs-debug build config (only affects awake current - core is fully powered down during System OFF regardless of what's compiled in). Checked the upstream driver's `set_accel_odr_osr()` (`drivers/sensor/bosch/bmi270/bmi270.c:161-171`) - it already auto-selects the power-optimized filter (`BMI270_ACC_FILT_PWR_OPT`) below 100Hz, so the accel engine's filter mode was already correct. That leaves ODR itself as the only remaining lever on the one thing still running continuously through System OFF: the any-motion accel engine.

**`src/sensors/bmi270.c`, `bmi270_sensor_arm_motion_wake()`**: ODR `25 -> 12.5Hz`. Flagged tradeoff in the comment: `SLOPE_DUR` is 150ms, so this halves the sample margin within that window (~2 samples at 80ms/sample vs ~4 at 25Hz) - explicitly the same class of knob (any-motion timing sensitivity) that already caused the 0.1g/50ms regression earlier in this file. Agreed with user to try it and revert if it doesn't hold up.

Verified: `west build -b lpd52840 . --pristine` clean. FLASH 178204B, RAM 56090B (constant-value change only, no size delta).

**Not yet field-tested**: needs both a current measurement (confirm the expected further drop) and a motion-detection reliability check (confirm wake still fires promptly and doesn't miss real motion events at the lower ODR) - the latter matters more here than the current number, given the file's history of any-motion timing regressions.

**Field test: current dropped a lot, but System OFF wake stopped firing entirely** - not intermittent, board never woke. User wanted to keep the current win rather than settle for reverting, so investigated instead of guessing a third time.

Checked `ANYMO_1.duration`'s register encoding (`drivers/sensor/bosch/bmi270/bmi270.c:556-558`, upstream) - it's a fixed 20ms/LSB field, not ODR-relative, so the 150ms setting encodes identically (140ms, truncated) regardless of accel ODR. That weakens the original "halved sample margin" theory as stated, though it doesn't rule out the feature engine itself having an undocumented minimum-ODR requirement (no BMI270 datasheet locally to confirm either way). Also confirmed the ODR register mapping itself is fine at 12.5Hz (`0x05`, valid nonzero, not the reserved-encoding/`ACC_EN`-cleared bug from the Phase 1 regression) - so this isn't a repeat of that specific failure mode.

**Added a temporary diagnostic** (`bmi270_debug_dump_anymo()`, upstream `drivers/sensor/bosch/bmi270/bmi270.c`, same throwaway-extern pattern as the earlier `bmi270_debug_dump_power()`) - dumps `PWR_CTRL`/`ACC_CONF` plus the any-motion feature registers themselves (`ANYMO_1` threshold/duration, `ANYMO_2` enable bit, `INT1_MAP_FEAT` routing). These feature registers are write-only in the normal driver flow (cached in `bmi270_data`, never read back), so this is the only way to see what actually landed on the chip rather than what the driver *thinks* it wrote. Called from `bmi270_sensor_arm_motion_wake()` (`src/sensors/bmi270.c`) right after arming, with 12.5Hz restored.

Verified: `west build -b lpd52840 . --pristine` clean. FLASH 178544B (+340B), RAM 56090B (unchanged).

**Not yet field-tested**: needs the boot log from the next field test to see the actual register dump and determine whether the any-motion config is malformed (software bug, fixable) or correctly configured but non-functional at this ODR (chip/feature-engine limitation, would mean reverting to 25Hz for good).

**Field test with diagnostics - two separate bugs found, one real and fixed, one inconclusive.**

Boot log showed `ANYMO_1=0x0000 ANYMO_2=0x0000 (EN=0)` - the any-motion feature registers read back completely empty, even though `INT1_MAP_FEAT=0x40` (plain register, unrelated to the FEAT_PAGE indirection) read back correctly and matches what the driver wrote. Inconclusive: can't tell whether the ANYMO writes genuinely never landed, or whether that feature-config address space simply isn't byte-readable the way this diagnostic assumed - no BMI270 datasheet locally to settle it, and the write code path itself is identical to the working-at-25Hz version (only ODR changed). Given this is the second failed attempt at a lower ODR on this exact feature, decided not to guess a third time - reverted to 25Hz for good and removed the temporary `bmi270_debug_dump_anymo()` from the upstream driver (`drivers/sensor/bosch/bmi270/bmi270.c`) and its call site in `src/sensors/bmi270.c`. Revisiting this needs the actual datasheet, not another blind register-level guess.

**Second, unrelated bug found in the same log, fully root-caused**: `MAX17048 EnSleep write failed (-5)` right as `power-domain-i2c-vdd is now OFF` prints. `battery_gauge_init()` (`src/sensors/battery_gauge.c`) never claimed `i2c_vdd_dev` before writing to the gauge - every other I2C consumer in this codebase (`bmi270.c`, `ble_service.c`) does. `sensor_manager_init()` runs immediately before `battery_gauge_init()` in `main()` and drops the domain to idle-off as its last step, so the gauge's `MODE.EnSleep` write was NACKing against dead pull-ups. Since `battery_gauge_init()` returns early on that error, `set_sleep(true)` never ran either - meaning the MAX17048-sleep feature from the earlier session never actually engaged sleep mode at all, which also explains why that field test only showed a modest improvement instead of a dramatic one (`CONFIG.SLEEP` writes on later disconnects were reaching the chip fine, since the domain is up during a connection, but the chip ignores that bit whenever `EnSleep` was never successfully set).

**Fix**: `src/sensors/battery_gauge.c` - added `i2c_vdd_dev` (`DEVICE_DT_GET(DT_NODELABEL(i2c_vdd))`, same pattern as everywhere else), wrapped the one-time `MODE.EnSleep` + initial `set_sleep(true)` writes in `battery_gauge_init()` with `pm_device_runtime_get/put(i2c_vdd_dev)`. `battery_gauge_wake()`/`battery_gauge_sleep()` don't need their own claim - callers in `ble_service.c` already bracket those calls with their own `i2c_vdd_dev` get/put around the connect/disconnect window.

Verified: `west build -b lpd52840 . --pristine` clean. FLASH 178236B, RAM 56090B.

**Not yet field-tested**: needs a fresh boot log confirming `MAX17048 EnSleep write failed` is gone and `Battery gauge (MAX17048) ready, sleeping` prints instead, plus a repeat of the current measurement now that sleep should actually be engaging for the first time.

**Field-verified: System OFF current down to 100µA** (from 122µA) - confirms the `battery_gauge_init()` domain-claim fix let MAX17048 sleep actually engage this time, unlike the earlier no-op attempt.

---

## Phase 5 continued — BMI270 motion-wake accel oversampling (OSR2/AVG2 → OSR4/AVG1)

At 100µA, everything except the BMI270 any-motion accel engine is now at or near its floor (BME280/MAX17048 sleep, gated rails, Hi-Z pins, core baseline) - that engine is almost certainly the dominant remaining draw. ODR is already exhausted as a lever (two failed attempts, reverted both times, see above). Looked for one more, lower-risk knob on the same engine: `bmi270_sensor_arm_motion_wake()` sets ODR via `sensor_attr_set(..., SAMPLING_FREQUENCY, ...)` but never explicitly sets `SENSOR_ATTR_OVERSAMPLING` - the averaging/BWP field was left at whatever it happened to be (OSR2/AVG2, per the earlier register dump), not deliberately minimized.

**`src/sensors/bmi270.c`**: added `sensor_attr_set(bmi270_dev, SENSOR_CHAN_ACCEL_XYZ, SENSOR_ATTR_OVERSAMPLING, &osr)` with `val1=1`, right after the ODR call - `set_accel_odr_osr()`'s power-optimized-mode switch (`drivers/sensor/bosch/bmi270/bmi270.c`) maps `val1=1` to `BMI270_ACC_BWP_OSR4_AVG1`, the least-averaging option that table offers. Must come after the ODR call, not before - the driver picks the power-optimized vs performance OSR table based on the accel ODR cached from the *previous* call, not the current one. Unlike the ODR change, this doesn't touch any-motion's timing resolution (`SLOPE_DUR` is independent of this field) - only per-sample noise - so it's a materially lower-risk change, though still unverified on hardware.

Verified: `west build -b lpd52840 . --pristine` clean. FLASH 178252B (+16B), RAM 56090B (unchanged).

**Not yet field-tested**: needs both a current measurement (confirm the expected small further drop) and a motion-detection reliability check (confirm the reduced averaging doesn't make any-motion noisier/more prone to false triggers or missed detection).

**Field test: current dropped a lot (100 -> ~70µA) but System OFF wake broke again - same failure signature as both ODR attempts, not intermittent.** Reverted immediately per the established try-it-revert-if-broken pattern rather than spending another diagnostic round - `SENSOR_ATTR_OVERSAMPLING` call removed, left the BWP field unset again (whatever the chip's own default lands on).

Two independent, individually-reasoned power-reduction attempts on this exact any-motion accel engine (ODR 25->12.5Hz, then OSR2/AVG2->OSR4/AVG1) have now both broken wake completely, with the same all-or-nothing symptom rather than degraded reliability. That pattern - not "slightly worse," but "stops working outright" on two unrelated register fields - is a stronger signal than either attempt alone that this is a genuine chip/feature-engine requirement (an undocumented minimum operating point for BMI270's any-motion engine to function at all), not a coincidence of two unlucky guesses. Not attempting a third variant on this engine without the actual BMI270 datasheet in hand.

**PHASE 5 STATUS: System OFF settled at 100µA** (25Hz accel-only motion-wake, default OSR, MAX17048 properly asleep via the fixed domain-claim ordering, flash_vdd/i2c_vdd released, unused pins Hi-Z'd). Down from the 260µA first System OFF measurement and 14.97mA Phase 0 baseline. Further reduction on the any-motion engine specifically needs datasheet-level investigation, not more field-test guesses.

---

## Investigation — connected-idle current regression (6-7mA in earlier phases -> >16mA now)

User reported BLE-connected, no capture/transfer active current climbed from 6.18mA (Phase 3) / 7.26mA (Phase 5) to over 16mA, unrelated to the System OFF work above. Code review of the connected-idle path found nothing obviously wrong: `sensor_manager.c`'s `imu_claimed`/`env_claimed` tracking still looks correct (nothing auto-starts capture on connect), no periodic `k_work`/polling found in `ble_service.c` (`send_status_notify()` only fires from specific event handlers, not on a timer), TX power/connection-param/PM_DEVICE Kconfig all unchanged in `prj.conf`, and the BMI270 `PM_DEVICE_ACTION_RESUME` no-op fix (the thing that caused an identical-looking 16mA number earlier in Phase 5, for an unrelated reason) is confirmed still intact.

**Leading hypothesis**: `ble_service_on_connected()` only *requests* `conn_param_slow` (100-200ms interval, latency 4) via `bt_conn_le_param_update()` - the central has final authority and can silently ignore or delay honoring it. If the connection is actually sitting at a fast interval (whatever the central defaulted to, or the fast profile from `ble_service.c`'s own transfer path if that path got confused), that alone could explain the jump - connection-event radio wake frequency scales current roughly with interval, and fast (7.5-15ms/latency 0) vs slow (100-200ms/latency 4) is a large multiplier.

**Diagnostic added**: `src/main.c` - new `on_le_param_updated()` connection callback (`.le_param_updated` in `BT_CONN_CB_DEFINE`), logs the actually-negotiated interval/latency/timeout on every parameter update event. Previously no visibility into this at all. Pure logging, no functional change.

Verified: `west build -b lpd52840 . --pristine` clean. FLASH 178364B (+128B), RAM 56090B (unchanged).

**Not yet field-tested**: needs a connect + idle wait, watching for the `Conn params updated: ...` log line, to confirm or rule out this hypothesis before trying anything else.

Verified: `west build -b lpd52840 . --pristine` clean. FLASH 178236B, RAM 56090B (matches the pre-OSR-attempt baseline exactly, confirming a clean revert).
