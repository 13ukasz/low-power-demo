# low-power-demo

A Zephyr RTOS application for a custom sensor board, developed and tested on the nRF52840 DK.

The board logs environmental (BME280) and inertial (BMI270) data to external flash and hands it to a phone over BLE on request. Between sessions it sleeps in nRF52 System OFF and wakes up on motion. The project was built as the test platform for the master's thesis *Wykorzystanie Zephyr RTOS w systemach wbudowanych o niskim poborze energii* (*Utilization of Zephyr RTOS in Low-Power Embedded Systems*), Łukasz Bogacz, AGH University of Krakow, 2026. The results below come from that thesis.

## Hardware (lpd52840)

| Part | Role |
|---|---|
| nRF52840 | SoC, BLE |
| BMI270 | IMU, any-motion interrupt used as the System OFF wake source |
| BME280 | temperature / pressure / humidity |
| MAX17048 | battery fuel gauge |
| W25Q128JV | 16 MB QSPI NOR flash for sensor data |
| TPS62842 | 3.3 V buck converter |
| 2 × SIP32431 | load switches for the I2C pull-ups and for the flash supply |

Power source: 1S Li-ion, 1050 mAh.

## Power optimization results

Current was measured with a Nordic Power Profiler Kit II, with the J-Link disconnected, in four device states:

- **Idle**: no BLE connection. From phase 4 on, this is System OFF.
- **Connected**: BLE connection to a phone, no acquisition.
- **Acquisition**: BME280 every 3 s, IMU at 100 Hz, BLE connected.
- **BLE transfer**: sending stored data to the phone.

The work went in phases, each building on the previous one:

| Phase | What changed |
|---|---|
| Base | Fully working app with no power management. Zephyr PM off, peripheral rails always on, BLE tuned for throughput. |
| 0 | Zephyr power management subsystem enabled (`CONFIG_PM`, `PM_DEVICE`, `PM_DEVICE_RUNTIME`). |
| 1 | Idle cleanup: dynamic BLE connection interval, advertising duty cycle. |
| 2 | Peripheral power domains: I2C pull-up rail as a `power-domain-gpio` with Device Runtime PM, QSPI flash deep power-down, TX power lowered to −8 dBm. |
| 3 | Lower NVS write cadence for metadata. |
| 4 | System OFF with BMI270 any-motion wake. Advertising only for 15 s after boot or disconnect. |
| 5 | Sleep-current pass: flash supply on its own power domain (cut whenever flash is idle), MAX17048 put to sleep, BME280 sleep verified, BMI270 wake configuration, unused GPIOs set to Hi-Z. |

Measured current per state, in mA (supply 3.7 V):

| State | Base | Ph. 0 | Ph. 1 | Ph. 2 | Ph. 3 | Ph. 4 | Ph. 5 | Reduction |
|---|---|---|---|---|---|---|---|---|
| Idle | 14.10 | 14.97 | 13.59 | 9.25 | 6.24 | 0.144 | **0.104** | 99.3% |
| Connected | 14.48 | 15.42 | 13.60 | 9.44 | 6.18 | 7.26 | **0.507** | 96.5% |
| Acquisition | 15.52 | 17.30 | 16.62 | 16.28 | 16.08 | 16.80 | **9.29** | 40.1% |
| BLE transfer | 18.70 | 19.75 | 17.06 | 15.50 | 15.64 | 15.10 | **9.69** | 48.2% |

Most of the gain is in idle: System OFF (phase 4) took it from milliamps to hundreds of microamps. The active states improve less, because the sensors and the radio have to run there anyway.

### System OFF floor

- **~104 µA at 3.7 V, ~20 µA at 3.3 V.** At 3.7 V the TPS62842 is switching, and its switching losses dominate what the sleeping board draws. At 3.3 V it drops out into pass-through and the losses disappear.
- **5.5 µA at 3.3 V** in a separate test that also put the BMI270 into full suspend and disconnected the wake line. That is within the datasheet sum for all parts (4.62 µA typical, 6.22 µA max), which confirms every part reaches its deepest sleep state. This test gives up motion wake, so it is **not** what this firmware does: here the BMI270 stays armed for motion wake, which costs about 15 µA.

### Estimated battery life (1050 mAh)

Profile = time share of idle / acquisition / connected / transfer:

| Profile | Share | Base | Phase 5 | Gain |
|---|---|---|---|---|
| 1, heavy use | 90 / 6 / 2 / 2 % | 3.1 days | 51 days | ≈ 17× |
| 2, moderate use | 95 / 3 / 1 / 1 % | 3.1 days | 91 days | ≈ 30× |
| 3, long-term monitoring | 99 / 0.5 / 0.25 / 0.25 % | 3.1 days | 250 days | ≈ 81× |

These are rough estimates: they ignore battery self-discharge and the Peukert effect.

### Notes on measuring

- An attached J-Link alone raised the measured current by more than 30%. Disconnect it.
- Supply voltage matters a lot in System OFF, because of the buck converter (see above).
- Late in the work, the test board's System OFF current drifted from ~100 µA to ~2 mA with no firmware change. This is most likely a hardware fault on that board.
- All results come from a single board and short measurement windows (tens of seconds).

## Prerequisites

Follow the official [Zephyr Getting Started Guide](https://docs.zephyrproject.org/3.7.0/develop/getting_started/index.html) to install all required dependencies.

## Setting up the workspace

Create a virtual environment and install West:

```bash
mkdir ~/workdir
python3 -m venv ~/workdir/.venv
source ~/workdir/.venv/bin/activate
pip install west
```

Initialize the workspace from this repository and fetch all dependencies:

```bash
west init -m git@github.com:13ukasz/low-power-demo.git ~/workdir
cd ~/workdir
west update
```

Install Python dependencies required by Zephyr:

```bash
pip install -r ~/workdir/zephyr/scripts/requirements.txt
```

## Building

```bash
cd ~/workdir/low-power-demo
west build -p always -b nrf52840dk/nrf52840
```

## Flashing

Connect the nRF52840 DK via USB, then:

```bash
west flash
```

## Building for the custom board (lpd52840)

The repo registers itself as a Zephyr module (`zephyr/module.yml`, `board_root: .`), so the custom board is auto-discovered after `west update` — no `-DBOARD_ROOT` needed:

```bash
cd ~/workdir/low-power-demo
west update
west build -b lpd52840/nrf52840 -p always -d build/lpd52840 .
```

### Build profiles

- **Debug** (default, `prj.conf`): logging over the UART console and RTT.
- **Low power** (`release.conf`, opt-in): no logging, console, RTT or UART driver, and the UART pins go Hi-Z before System OFF. Use this one for current measurements:

```bash
west build -b lpd52840/nrf52840 -p always -d build/lpd52840 . -- -DEXTRA_CONF_FILE=release.conf
```

## Flashing (lpd52840)

Connect the custom board via its debug probe, then:

```bash
west flash -d build/lpd52840
```
