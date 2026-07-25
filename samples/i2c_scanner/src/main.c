#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/regulator.h>

#define I2C_NODE DT_ALIAS(i2c_bus)

int main(void)
{
#if DT_NODE_EXISTS(DT_ALIAS(i2c_vdd))
	const struct device *i2c_vdd = DEVICE_DT_GET(DT_ALIAS(i2c_vdd));

	if (!device_is_ready(i2c_vdd)) {
		printk("I2C VDD regulator not ready\n");
		return -1;
	}

	int vdd_ret = regulator_enable(i2c_vdd);

	if (vdd_ret < 0 && vdd_ret != -EALREADY) {
		printk("Failed to enable I2C VDD: %d\n", vdd_ret);
		return -1;
	}

	printk("I2C VDD power domain enabled\n");
	k_sleep(K_MSEC(10));
#endif

	const struct device *i2c_dev = DEVICE_DT_GET(I2C_NODE);

	if (!device_is_ready(i2c_dev)) {
		printk("I2C device not ready\n");
		return -1;
	}

	printk("Scanning I2C bus...\n");

	uint8_t found = 0;

	for (uint8_t i = 0x03; i <= 0x77; i++) {
		uint8_t dummy;
		int ret = i2c_read(i2c_dev, &dummy, 1, i);

		if (ret == 0) {
			printk("FOUND: 0x%02x\n", i);
			found++;
		} else {
			printk("0x%02x: err %d\n", i, ret);
		}
	}

	printk("Found %u device(s).\n", found);

	return 0;
}
