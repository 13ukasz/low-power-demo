# low-power-demo

A Zephyr RTOS application for a custom sensor board, developed and tested on the nRF52840 DK.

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

## Flashing (lpd52840)

Connect the custom board via its debug probe, then:

```bash
west flash -d build/lpd52840
```
