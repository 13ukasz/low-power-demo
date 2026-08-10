# imu_flash_stream_test

Standalone probe: does BMI270 sampling (I2C/TWIM) stall while a full
ping-pong RAM buffer drains to the onboard QSPI flash (erase + write)?

This exists to de-risk the storage design being considered for the main
app's high-rate IMU logging: a fixed-size RAM ring as a fast staging
buffer, with a background thread draining full chunks to external QSPI
flash instead of overwriting oldest samples. The open question was
whether a from-scratch double-buffer producer/consumer (I2C reader +
flash writer, two threads) would actually run concurrently on a single
Cortex-M4 core without one stalling the other.

**Board:** `lpd52840` only. The QSPI flash chip (`w25q128jv`) is only
present on the custom board, not the `nrf52840dk` — no DK overlay is
provided.

## Design

- Reader thread (`imu_reader`, prio 2): samples BMI270 at a fixed period
  into `buf[active]`. On full (256 samples = 4096 B = one flash sector),
  hands the chunk to the writer and flips to the other buffer.
- Writer thread (`flash_writer`, prio 5, lower priority): erases +
  writes the completed chunk to QSPI flash, then frees that buffer via
  semaphore so the reader can reuse it.
- `buf_free[2]` semaphores provide backpressure: if the writer hasn't
  finished by the time the reader wants that buffer back, the reader
  logs a stall instead of silently blocking forever.
- Flash region: first 4 sectors (16 KB) at offset 0, wrapped, so the
  test doesn't wear more of the chip than necessary across repeated
  runs.

I2C (BMI270) and QSPI (flash) are separate peripherals with separate
EasyDMA channels on the nRF52840 — the premise being tested is that they
don't contend for the same hardware, and Zephyr's interrupt/DMA-driven
drivers don't busy-wait the CPU for the duration of either transfer.

## Build & flash

```bash
source .venv/bin/activate
export ZEPHYR_BASE=/home/ukasz/workdir/zephyr

west build -p always -b lpd52840/nrf52840 -d build/imu_flash_stream_test \
  low-power-demo/samples/imu_flash_stream_test
west flash -d build/imu_flash_stream_test
```

Watch over UART console (115200 8N1). One line per completed chunk
(~every 2.5-3s):

```
chunk N -> 0x0XXXX: erase+write X ms | samples=... overruns=... max_jitter=...ms stalls=...
```

`overruns` = sampling cycle took >2x the expected period. `stalls` =
reader had to block waiting for the writer to free a buffer. Both
should stay at 0 if the design holds.

## Result: **concurrency works**

Tested on real hardware, 20 chunks / ~5129 samples, flash erase+write
bursts of 110-116 ms happening continuously throughout:

```
overruns=0  stalls=0  max_jitter=0ms   (unchanged across all 20 chunks)
```

I2C sampling never stalled while the QSPI erase/write was in flight.
Confirms: separate peripherals + DMA-driven drivers + reader thread at
higher priority than writer thread = no contention. The double-buffer
producer/consumer pattern is sound and safe to carry into the main
app's IMU storage path.

## Separate finding (not a concurrency problem): actual rate is ~85 Hz, not 100 Hz

Chunks landed every ~2.97 s instead of the expected 2.56 s (256 samples
÷ 100 Hz). Measured: 5129 samples / 60.07 s ≈ 85.4 Hz — consistently
~15% slow, present from the very first chunk (not a drift that
compounds over time from the flash writes).

**Cause:** the reader loop does `k_sleep(K_MSEC(PERIOD_MS))` *then*
`sensor_sample_fetch()`, sequentially. The fixed sleep doesn't account
for how long the fetch itself takes, so each cycle actually costs
`10 ms sleep + I2C transaction time`, not 10 ms flat. At 100 kHz I2C
(`clock-frequency = I2C_BITRATE_STANDARD` in the board dts), one BMI270
fetch (register-address write + repeated-start + ~12 bytes of
accel/gyro data) is roughly 1.3-1.6 ms — add that to the 10 ms sleep and
you land at ~87 Hz, matching what was measured. The fetch is
synchronous (blocks the calling thread on a semaphore until I2C DMA
completes — no busy-wait, but it does add real wall-clock time on top
of the sleep every cycle).

This is unrelated to the flash/concurrency question - it would happen
even with flash writes disabled entirely. **The main app has the exact
same pattern** in
[`src/sensors/sensor_manager.c`](../../src/sensors/sensor_manager.c)
(`k_msleep(period_ms)` immediately followed by `sensor_sample_fetch`),
so its "100 Hz" IMU capture is very likely also running ~15% slower
than configured today. Not fixed here - flagged for whoever picks up
the real capture-rate work. Fix would be an absolute-time wake target
(subtract elapsed fetch time each cycle, or use `k_timer` instead of a
drifting `k_msleep`) rather than a fixed post-fetch delay.

**Why this happens - two knobs, easy to conflate:**

1. **BMI270 hardware ODR** - set via `sensor_attr_set(..., SENSOR_ATTR_SAMPLING_FREQUENCY, &odr)`.
   Tells the chip's own internal ADC how fast to refresh its accel/gyro
   registers. A hardware clock inside the BMI270, independent of the
   MCU - has nothing to do with when firmware actually reads those
   registers.
2. **Firmware poll rate** - the `period_ms = 1000 / hz` then
   `k_msleep(period_ms)` loop. This is what actually determines
   samples-logged-per-second, and it's what was measured above.

Setting ODR=100Hz does not make the poll loop hit 100Hz - it only
guarantees the chip's registers are fresh enough that whatever rate you
*do* poll at, you're not reading stale data. The poll loop's fixed sleep
doesn't account for fetch time, so real period = `period_ms + fetch_time`,
not `period_ms`.

Since the actual poll rate (85 Hz) is still slower than the ODR (100 Hz),
there's no aliasing/stale-read risk here - the chip is always ahead of
the poll loop. But fewer samples are logged than the config claims, and
`ts_ms` timestamps end up evenly spaced at ~11.7 ms apart rather than the
intended 10 ms - a problem for anything downstream that assumes the
configured rate rather than reading the timestamps.

## Gotchas hit while building this

- **`CONFIG_LOG=y` is required** - it's easy to add `LOG_MODULE_REGISTER`
  and `LOG_INF/WRN/ERR` calls (matching the main app's style) and get
  silent output, because none of the other `samples/*_test` apps in this
  repo enable the log subsystem (they use bare `printk`). Without
  `CONFIG_LOG=y` in `prj.conf`, every `LOG_*` call compiles to nothing
  and only `printk()` output survives.

- **Building any sample in this repo was broken** until
  `zephyr/module.yml`'s `cmake: .` line was removed (kept `board_root: .`
  only). That line registered the main app's root `CMakeLists.txt` as a
  Zephyr module hook, so it got `add_subdirectory`'d into *every* build
  in the workspace regardless of which app you pointed `west build` at -
  dragging in `main.c`, `bme280.c`, `bmi270.c`, `battery_gauge.c` from
  the main app on top of whatever sample you were actually building.
  Confirmed this pre-dated this sample (the existing `bmi270_test`
  sample failed identically). Fixed as part of this work.
