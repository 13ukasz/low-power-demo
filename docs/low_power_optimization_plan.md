# Low-power optimization plan

Source: `todo.txt` (raw findings) + code read (`src/`, `boards/custom/lpd52840/`, `prj.conf`) + thesis chapters (wymagania energetyczne, analiza literaturowa). Ordered by expected impact, per lit-review "race to sleep" principle (Torres et al., Dzahir & Chia — sleep depth/duration dominates RTOS micro-opts) and BLE connInterval power law (Tosi et al.).

Correction vs todo.txt: item claiming QSPI flash is "for a chip main app never touches" is **stale**. `boards/custom/lpd52840/lpd52840_nrf52840.dts` defines `w25q128jv` under `&qspi`, and `data_store.c` (`IMU_FLASH_PRESENT`) actively uses it as the IMU sample ring (erase/write per 4KB sector via `imu_writer_fn`). Rail is not dead weight — but flash chip idle current (active mode) between sector writes still costs, addressed below via DPD instead of rail-cut.

Also stale: todo item "integrate MAX17048" — already done. `battery_gauge_init()`/`battery_gauge_read()` wired into `main.c` and `build_status_pkt()` (`ble_service.c:66-89`). Remaining gap: no adaptive throttling on low SOC (see Phase 5).

---

## Phase 0 — Foundation (blocks everything below)

**PM framework.** `prj.conf` has no `CONFIG_PM`, `CONFIG_PM_DEVICE`, `CONFIG_PM_DEVICE_RUNTIME`. Core only does default WFI/WFE idle, no device-level suspend. Add:
```
CONFIG_PM=y
CONFIG_PM_DEVICE=y
CONFIG_PM_DEVICE_RUNTIME=y
```
Everything else (I2C runtime suspend, QSPI DPD via PM hooks) depends on this.

---

## Phase 1 — Race-to-sleep: kill unconditional idle draw

Highest priority per lit review — sleep depth/duration dominates battery life more than RTOS/scheduler choice.

1. **BMI270 spins at boot — ATTEMPTED, REVERTED, field-measured to backfire.** `sensor_manager_init()` (`sensor_manager.c:17-25`) calls `bmi270_sensor_set_odr(active_cfg.imu_hz)` unconditionally at init — accel/gyro ADCs run continuously from power-up even though `capture_running` is false until BLE start cmd. Tried: leave BMI270 in suspend via `bmi270_sensor_set_odr(0)` at init, apply ODR only in `sensor_manager_start()`, revert to standby in `sensor_manager_stop()`. **Real hardware measurement showed this increased idle current, not decreased it** (see `docs/low_power_optimization_changelog.md` "Field bisection" section) — root cause: the Zephyr BMI270 driver's odr=0 path assumes `PWR_CONF.adv_pwr_save` is enabled, which it isn't in this app's init path, leaving the chip in a worse-than-running state. Reverted to the original always-set-real-ODR-at-init behavior. Needs a proper register-level fix (explicitly enable adv_pwr_save first, or find the driver's actual correct suspend sequence) before retrying — do not just reapply `set_odr(0)`.

2. **Main thread busy-wait.** `main.c:98-100`: `while(1) k_sleep(K_SECONDS(30))` does nothing useful, just prevents idle-loop cleanliness. Trivial, free — swap to not spawning a periodic wake (main thread can just fall through / `K_FOREVER` sleep once).

3. **BLE connInterval hardcoded fast.** `ble_service_on_connected()` (`ble_service.c:430-446`) always requests `interval_min=6/interval_max=12` (7.5–15ms), `latency=0` — a high-current profile held for the *whole* connection. Per Tosi et al. (cited rozdzial2), BLE radio current drops **exponentially** with connInterval (3200µA @ min interval → ~13µA @ 2s). Only `BOARD_TRANSFERRING` needs fast interval. Fix: request slow interval (100–500ms) + `latency>0` on connect / when idle-or-capturing-only; renegotiate tight params only when a transfer cmd (`CMD_TRANSFER_IMU`/`CMD_TRANSFER_ENV`) starts, revert after `xfer_thread_fn` completes.

4. **Advertising duty cycle.** `main.c` uses `BT_LE_ADV_CONN` default fast params, indefinite. If discovery latency is tolerable, lengthen `advInterval` when not expecting imminent connection (e.g. slow down after N seconds unconnected).

---

## Phase 2 — Peripheral power domains

5. **QSPI flash: DPD, not blind rail-cut — DONE, free.** `w25q128jv` already declares `has-dpd`, `t-enter-dpd = <3000>`, `t-exit-dpd = <3000>` in the overlay. Turned out this needs zero app code: `qspi_acquire()`/`qspi_release()` (`nrf_qspi_nor.c:302-354`) already wrap every `flash_erase/write/read` with `pm_device_runtime_get/put()`, and `qspi_suspend()` (`:1265-1284`) already calls `enter_dpd()` from its PM action — all unlocked automatically by Phase 0's `CONFIG_PM_DEVICE_RUNTIME`. Nothing to build.

    **Known caveat (observed after Phase 0):** Occasionally seen in logs: `qspi_nor: pm_device_runtime_put failed: -16` right after a sector erase. Cause: `qspi_suspend()` checks `nrfx_qspi_mem_busy_check()` before entering DPD, and the flash chip can still report WIP busy at that exact instant post-erase. Non-fatal — the erase/write itself already succeeded, driver just skips that one DPD-entry attempt and retries on the next op. Left as-is; rare enough (bounded by sector-fill cadence) not to be worth a retry/backoff.

6. **Dynamic I2C rail gating — DONE, via PM_DEVICE power domain, not the regulator API.** `i2c_vdd` (`lpd52840_nrf52840.dts`) converted from `regulator-fixed` to `power-domain-gpio` (Zephyr's `CONFIG_PM_DEVICE_POWER_DOMAIN` framework) rather than manual `regulator_enable/disable()` — gives one uniform `pm_device_runtime_get/put()` API across all three I2C consumers instead of a regulator-specific one. BMI270 didn't have PM_DEVICE support at all (patched into the upstream driver, see changelog); BME280 already did; the battery gauge isn't a Zephyr device and votes directly on the domain device from `ble_service.c`. Full derivation and every file touched: `docs/low_power_optimization_changelog.md`, Phase 2 section. This also incidentally re-attempts item 1's original goal (BMI270 not spinning at boot) through a mechanism that doesn't share the failure mode of the earlier attempt — worth re-measuring.

7. **TX power.** No `CONFIG_BT_CTLR_TX_POWER_DBM` set in `prj.conf` — defaults apply. Tune down explicitly if range budget allows (range/energy tradeoff — thesis literature review notes ~33m theoretical range at +8dBm/-70dBm sensitivity, so headroom likely exists for a short-range demo).

---

## Phase 3 — Storage write cost

8. **NVS meta write cadence — DONE.** `data_store_env_push()` calls `env_save_meta()` — a second `nvs_write` — on *every* push, i.e. every ENV interval (default 10s: 2 flash writes/10s indefinitely). Same pattern in IMU path is fine (`imu_save_meta()` only fires once per completed 4KB sector, not per sample). Fixed: meta now persisted every `ENV_META_WRITE_INTERVAL` (8) samples instead of every one, plus always on the very first push (baseline). Boot recovery replay-scans forward from the last snapshot using each sample's own `ts_ms` (monotonic within a boot session) to recover samples written after the last checkpoint but before an unexpected reset. Full detail: `docs/low_power_optimization_changelog.md`, Phase 3. Field-verification of the replay path itself (actual crash test) still pending.

---

## Phase 4 — Debug/release config split

9. **Logging/console power cost — DONE.** `CONFIG_UART_CONSOLE=y` + `CONFIG_LOG_DEFAULT_LEVEL=3` + `CONFIG_USE_SEGGER_RTT=y` (board defconfig) — turned out both `LOG_BACKEND_UART` and `LOG_BACKEND_RTT` default to `y` from these, so every log line was being formatted and pushed out over *two* backends simultaneously. Added `release.conf`, an opt-in Kconfig fragment (`west build -b lpd52840 . -- -DEXTRA_CONF_FILE=release.conf`) that drops to `LOG_DEFAULT_LEVEL=2` (WRN), `LOG_MODE_MINIMAL=y`, and disables both `UART_CONSOLE` and `USE_SEGGER_RTT` entirely — for genuine standalone power-characterization runs, not iterative debugging (RTT only works with J-Link attached anyway, and Phase 3 already showed J-Link attached skews the reading on its own). Debug build (`prj.conf` + board defconfig, plain `west build -b lpd52840 .`) completely untouched. Verified footprint delta: 155388B flash / 52442B RAM (release) vs 166668B / 55962B (debug) — confirms the config actually compiled out real code, not a no-op.

---

## Phase 5 — Stretch goals — **DONE** (items 10, 12; item 11 skipped by choice)

Field-verified end to end on real hardware: boot grace guard, 15s advertising window, System OFF entry, wake-pin level-check safety net (bounce-loop fix), GPIO/SENSE motion wake, reset-cause log on next boot. System OFF current 260µA → 170µA, idle current also improved, after tracking down and fixing a domain-hold regression that had broken wake (see changelog). Item 11 explicitly deferred, not attempted. `bat-int-gpios` (MAX17048 ALERT as wake source) remains an unwired DT placeholder — no driver, out of scope for this phase.

10. **System OFF / hibernate — DONE.** For real shelf-life numbers: full System OFF (wake on GPIO/RTC) when disconnected+idle for extended period, if product use case allows "sleep until button/BLE" mode. Bigger scope than Phases 0-4 — separate design pass (RAM retention vs full re-init on wake, NVS state consistency across System OFF).

    **Hardware correction** (from the board's designer): `i2c_vdd` only switches the I2C bus pull-up resistors, not chip power — BMI270/BME280/MAX17048 stay continuously powered regardless of that domain's state, and INT1/INT2/ALERT assertion is autonomous in each chip, needing no I2C transaction once armed. This removes what looked like a conflict between Phase 2's rail-gating and any motion-wake design. Full detail: `docs/low_power_optimization_changelog.md`, Phase 5.

    **Interrupt bring-up — DONE, field-confirmed.** `irq-gpios` on the `bmi270` devicetree node (`boards/lpd52840_nrf52840.overlay`), polarity active-LOW (matches upstream driver's `bmi270_init_interrupts()`; old `zephyr_user` placeholders had this backwards, fixed). `CONFIG_BMI270_TRIGGER_GLOBAL_THREAD=y`. `src/sensors/bmi270.c` arms `SENSOR_TRIG_MOTION` continuously (0.4g/150ms, 25Hz monitoring ODR — raised from an initial 0.1g/50ms that proved too sensitive and left the wake pin stuck asserted, see changelog). Domain claimed only transiently while arming, not held — holding it was tried as a bounce-loop fix, field-confirmed to *break* wake instead and cost extra System OFF current, reverted. Wake-pin level-check in `main.c` (`adv_sleep_work_handler()`) defers System OFF a few seconds if the pin still reads active instead of committing to a sleep that would bounce right back. `bat-int-gpios` (MAX17048 ALERT) remains an unwired placeholder — no driver, deferred.

12. **Motion-gated advertising — DONE, field-verified, implemented differently than originally scoped (more optimal).** Original idea: keep the device continuously powered, toggle advertising on/off based on motion. Actually built: unified with item 10 instead — advertising (single slow-interval profile, 1-1.2s) runs for a 15s window at boot and after every disconnect; no connection within that window → full System OFF; motion (BMI270 INT1) wakes it via a hardware reset, which naturally starts a fresh advertising window. This powers the whole chip down between events instead of just idling it, which is strictly better than the original "stay awake, gate the radio" scope. Replaced Phase 1's old fast/slow advertising duty cycle and item 10's old 60s idle-timeout with this one mechanism. Full detail: `docs/low_power_optimization_changelog.md`, Phase 5.

    **Boot safety grace period.** Don't let the first System OFF transition happen before ~15s post-boot. Rationale: if a wake source is ever misconfigured (wrong pin, wrong polarity, sense not latched) the board goes dark with no way back in except power-cycle + reflash — and if that happens repeatedly during bring-up, it's easy to end up chasing a "bricked" board that's actually just asleep. A fixed grace window guarantees a debugger/RTT/J-Link has time to attach and intervene before the first sleep entry, on every boot. Implementation: gate the System OFF trigger behind a `k_timer` (or `k_uptime_get()` check) started in `main()`, `K_SECONDS(15)`, not armed until it fires — same pattern regardless of what ultimately triggers sleep (idle timeout, BLE disconnect, etc). Applies only to the *first* entry after boot; normal sleep/wake cycles after that aren't throttled.

11. **Battery-aware throttling — SKIPPED for this phase, by choice.** MAX17048 integration (`battery_gauge.c`) already reports `batt_mv`/`batt_soc` over the status characteristic (`ble_service.c:71-88`) — that reporting is pure UX/cosmetic, no consumption impact of its own. Actually wiring it to adaptive behavior (drop IMU ODR / lengthen ENV interval under a low-SOC threshold, via `sensor_manager_get_config()`/`sensor_manager_configure()`) would be a real power lever, but wasn't attempted — left open for a future pass if needed.

---

## Suggested execution order

Phase 0 → Phase 1 (items 1, 3, 4; item 2 is free, do anytime) → Phase 2 → Phase 3 → Phase 4 → Phase 5. Phases 0-1 give the largest measured wins per cited literature (sleep depth/duration + connInterval dominate over peripheral/software micro-opts); validate each phase empirically before the next, ideally with a current-profiler (PPK2-class, per methodology used in cited Dzahir & Chia study) against the thesis's dedicated tests/optimization chapter.
