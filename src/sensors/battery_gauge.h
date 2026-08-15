#pragma once

#include <stdint.h>

/*
 * MAX17048G+ fuel gauge, I2C addr 0x36. No native Zephyr driver - raw
 * register access. VCELL: battery voltage. SOC: state of charge.
 */

int battery_gauge_init(void);

/* Returns 0 and fills both outputs, or a negative errno on I2C failure. */
int battery_gauge_read(uint16_t *vcell_mv, uint8_t *soc_pct);

/* Chip starts asleep after battery_gauge_init() (CONFIG.SLEEP set, halts
 * ADC conversion, ~1uA vs the chip's default continuous-conversion
 * current). Call wake() before the first read of a connection, sleep()
 * once done - only ever read while BLE-connected, see ble_service.c. */
int battery_gauge_wake(void);
int battery_gauge_sleep(void);
