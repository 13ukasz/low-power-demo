#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/regulator.h>

#define MAX17048_ADDR       0x36
#define MAX17048_REG_VCELL  0x02
#define MAX17048_REG_SOC    0x04
#define MAX17048_REG_VERSION 0x08

#define I2C_NODE DT_ALIAS(i2c_bus)

static int read_reg16(const struct device *i2c, uint8_t reg, uint16_t *out)
{
	uint8_t buf[2];
	int rc = i2c_write(i2c, &reg, 1, MAX17048_ADDR);

	if (rc) {
		return rc;
	}

	rc = i2c_read(i2c, buf, sizeof(buf), MAX17048_ADDR);
	if (rc) {
		return rc;
	}

	*out = ((uint16_t)buf[0] << 8) | buf[1];
	return 0;
}

int main(void)
{
#if DT_NODE_EXISTS(DT_ALIAS(i2c_vdd))
	/* Belt-and-suspenders check - board dts already does regulator-boot-on. */
	const struct device *i2c_vdd = DEVICE_DT_GET(DT_ALIAS(i2c_vdd));

	if (device_is_ready(i2c_vdd)) {
		int vdd_rc = regulator_enable(i2c_vdd);

		printk("i2c_vdd regulator_enable: %d (0 or -EALREADY = fine)\n", vdd_rc);
	} else {
		printk("i2c_vdd regulator device not ready\n");
	}
#endif

	const struct device *i2c = DEVICE_DT_GET(I2C_NODE);

	if (!device_is_ready(i2c)) {
		printk("I2C bus not ready\n");
		return -1;
	}

	uint16_t version;
	int rc = read_reg16(i2c, MAX17048_REG_VERSION, &version);

	if (rc) {
		printk("VERSION read failed: err %d\n", rc);
		return -1;
	}

	printk("MAX17048 ready (version 0x%04x)\n", version);

	while (1) {
		uint16_t vcell_raw, soc_raw;

		rc = read_reg16(i2c, MAX17048_REG_VCELL, &vcell_raw);
		if (rc) {
			printk("VCELL read err %d\n", rc);
			k_sleep(K_SECONDS(1));
			continue;
		}

		rc = read_reg16(i2c, MAX17048_REG_SOC, &soc_raw);
		if (rc) {
			printk("SOC read err %d\n", rc);
			k_sleep(K_SECONDS(1));
			continue;
		}

		/* VCELL: 78.125 uV/LSB. SOC: MSB = whole %, LSB = 1/256 %. */
		uint32_t vcell_mv = (vcell_raw * 78125UL) / 1000000UL;
		uint32_t soc_pct_x100 = ((uint32_t)soc_raw * 100UL) / 256UL;

		printk("VCELL: %u mV (raw 0x%04x)  SOC: %u.%02u%% (raw 0x%04x)\n",
		       vcell_mv, vcell_raw, soc_pct_x100 / 100, soc_pct_x100 % 100, soc_raw);

		k_sleep(K_SECONDS(1));
	}

	return 0;
}
