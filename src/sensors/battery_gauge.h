#pragma once

#include <stdint.h>

/*
 * MAX17048G+ fuel gauge, I2C addr 0x36. No native Zephyr driver - raw
 * register access. VCELL: battery voltage. SOC: state of charge.
 */

int battery_gauge_init(void);

/* Returns 0 and fills both outputs, or a negative errno on I2C failure. */
int battery_gauge_read(uint16_t *vcell_mv, uint8_t *soc_pct);
