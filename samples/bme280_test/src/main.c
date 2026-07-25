#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>

int main(void)
{
	const struct device *bme280 = DEVICE_DT_GET_ONE(bosch_bme280);

	if (!device_is_ready(bme280)) {
		printk("BME280 not ready\n");
		return -1;
	}

	printk("BME280 ready\n");

	while (1) {
		int rc = sensor_sample_fetch(bme280);

		if (rc) {
			printk("fetch err %d\n", rc);
			k_sleep(K_MSEC(1000));
			continue;
		}

		struct sensor_value temp, press, hum;

		sensor_channel_get(bme280, SENSOR_CHAN_AMBIENT_TEMP, &temp);
		sensor_channel_get(bme280, SENSOR_CHAN_PRESS, &press);
		sensor_channel_get(bme280, SENSOR_CHAN_HUMIDITY, &hum);

		printk("temp: %d.%06d C  press: %d.%06d kPa  hum: %d.%06d %%RH\n",
		       temp.val1, temp.val2,
		       press.val1, press.val2,
		       hum.val1, hum.val2);

		k_sleep(K_MSEC(1000));
	}

	return 0;
}
