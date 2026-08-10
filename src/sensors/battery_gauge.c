#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/logging/log.h>

#include "battery_gauge.h"

LOG_MODULE_REGISTER(battery_gauge, LOG_LEVEL_INF);

#define MAX17048_ADDR        0x36
#define MAX17048_REG_VCELL   0x02
#define MAX17048_REG_SOC     0x04

#define I2C_NODE DT_ALIAS(i2c_bus)

static const struct device *i2c_dev;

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

int battery_gauge_init(void)
{
	i2c_dev = DEVICE_DT_GET(I2C_NODE);

	if (!device_is_ready(i2c_dev)) {
		LOG_ERR("I2C bus not ready");
		i2c_dev = NULL;
		return -ENODEV;
	}

	LOG_INF("Battery gauge (MAX17048) ready");
	return 0;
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
