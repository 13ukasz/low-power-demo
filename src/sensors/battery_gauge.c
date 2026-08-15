#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/logging/log.h>

#include "battery_gauge.h"

LOG_MODULE_REGISTER(battery_gauge, LOG_LEVEL_INF);

#define MAX17048_ADDR        0x36
#define MAX17048_REG_VCELL   0x02
#define MAX17048_REG_SOC     0x04
#define MAX17048_REG_MODE    0x06
#define MAX17048_REG_CONFIG  0x0C

/* Bit positions per common MAX17048/49 reference drivers (Adafruit/
 * SparkFun) - NOT verified against the datasheet locally, no copy in this
 * repo. Double-check against the actual MAX17048 datasheet register map
 * before relying on this on hardware.
 * MODE.EnSleep (bit 13) - must be set once before CONFIG.SLEEP has any
 * effect; without it the chip ignores the sleep bit entirely.
 * CONFIG.SLEEP (bit 7, low byte) - halts ADC conversion while set; VCELL/
 * SOC keep returning the last converted value, not garbage, so a read
 * right after waking is stale-but-valid, not invalid. RCOMP (high byte)
 * and ATHD/ALSC/ALRT (low byte, other bits) are preserved via
 * read-modify-write - RCOMP may be temperature/battery-chemistry
 * calibrated, must not be clobbered by a blind register write. */
#define MAX17048_MODE_ENSLEEP_BIT    (1U << 13)
#define MAX17048_CONFIG_SLEEP_BIT    (1U << 7)

#define I2C_NODE DT_ALIAS(i2c_bus)

static const struct device *i2c_dev;

/* i2c_vdd power domain (see board dts) - same pattern as bmi270.c/
 * ble_service.c. sensor_manager_init() (called before battery_gauge_init()
 * in main()) drops this domain to idle-off as its last step, so without
 * claiming it here first, the MODE/CONFIG writes below silently NACK (-5)
 * against dead pull-ups - the exact bug that broke the EnSleep write. */
static const struct device *i2c_vdd_dev = DEVICE_DT_GET(DT_NODELABEL(i2c_vdd));

static int read_reg16(uint8_t reg, uint16_t *out)
{
	uint8_t buf[2];
	int rc = i2c_write(i2c_dev, &reg, 1, MAX17048_ADDR);

	if (rc) {
		return rc;
	}

	rc = i2c_read(i2c_dev, buf, sizeof(buf), MAX17048_ADDR);
	if (rc) {
		return rc;
	}

	*out = ((uint16_t)buf[0] << 8) | buf[1];
	return 0;
}

static int write_reg16(uint8_t reg, uint16_t val)
{
	uint8_t buf[3] = { reg, (uint8_t)(val >> 8), (uint8_t)val };

	return i2c_write(i2c_dev, buf, sizeof(buf), MAX17048_ADDR);
}

static int set_sleep(bool sleep)
{
	uint16_t cfg;
	int rc = read_reg16(MAX17048_REG_CONFIG, &cfg);

	if (rc) {
		return rc;
	}

	if (sleep) {
		cfg |= MAX17048_CONFIG_SLEEP_BIT;
	} else {
		cfg &= ~MAX17048_CONFIG_SLEEP_BIT;
	}

	return write_reg16(MAX17048_REG_CONFIG, cfg);
}

int battery_gauge_init(void)
{
	i2c_dev = DEVICE_DT_GET(I2C_NODE);

	if (!device_is_ready(i2c_dev)) {
		LOG_ERR("I2C bus not ready");
		i2c_dev = NULL;
		return -ENODEV;
	}

	/* Resume the bus for the one-time setup writes below - see
	 * i2c_vdd_dev comment above. */
	pm_device_runtime_get(i2c_vdd_dev);

	/* One-time: allow the chip to honor CONFIG.SLEEP at all (ignored
	 * otherwise). Only the two writable MODE bits (QuickStart/EnSleep)
	 * are meaningful - writing just EnSleep=1 matches how known
	 * reference drivers do this (no read-modify-write needed here). */
	int rc = write_reg16(MAX17048_REG_MODE, MAX17048_MODE_ENSLEEP_BIT);

	if (rc) {
		LOG_ERR("MAX17048 EnSleep write failed (%d)", rc);
		pm_device_runtime_put(i2c_vdd_dev);
		return rc;
	}

	/* Start asleep - woken explicitly around each BLE connection
	 * (ble_service_on_connected()/on_disconnected()), the only time
	 * battery_gauge_read() is ever called. Covers the boot-then-never-
	 * connected path too (advertise, nobody connects, straight to
	 * System OFF) - nothing else would have put it to sleep otherwise. */
	rc = set_sleep(true);
	pm_device_runtime_put(i2c_vdd_dev);
	if (rc) {
		LOG_ERR("MAX17048 initial sleep failed (%d)", rc);
		return rc;
	}

	LOG_INF("Battery gauge (MAX17048) ready, sleeping");
	return 0;
}

int battery_gauge_wake(void)
{
	if (!i2c_dev) {
		return -ENODEV;
	}
	return set_sleep(false);
}

int battery_gauge_sleep(void)
{
	if (!i2c_dev) {
		return -ENODEV;
	}
	return set_sleep(true);
}

int battery_gauge_read(uint16_t *vcell_mv, uint8_t *soc_pct)
{
	if (!i2c_dev) {
		return -ENODEV;
	}

	uint16_t vcell_raw, soc_raw;
	int rc = read_reg16(MAX17048_REG_VCELL, &vcell_raw);

	if (rc) {
		return rc;
	}

	rc = read_reg16(MAX17048_REG_SOC, &soc_raw);
	if (rc) {
		return rc;
	}

	/* VCELL: 78.125 uV/LSB. SOC: MSB = whole percent. */
	*vcell_mv = (uint16_t)(((uint32_t)vcell_raw * 78125UL) / 1000000UL);
	*soc_pct  = (uint8_t)MIN(soc_raw >> 8, 100U);

	return 0;
}
