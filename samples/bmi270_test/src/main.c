#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>

int main(void)
{
	const struct device *bmi270 = DEVICE_DT_GET_ONE(bosch_bmi270);

	if (!device_is_ready(bmi270)) {
		printk("BMI270 not ready\n");
		return -1;
	}

	printk("BMI270 ready\n");

	struct sensor_value scale;

	scale.val1 = 4;
	scale.val2 = 0;
	sensor_attr_set(bmi270, SENSOR_CHAN_ACCEL_XYZ,
			SENSOR_ATTR_FULL_SCALE, &scale);

	scale.val1 = 500;
	scale.val2 = 0;
	sensor_attr_set(bmi270, SENSOR_CHAN_GYRO_XYZ,
			SENSOR_ATTR_FULL_SCALE, &scale);

	/* ODR also controls power mode - accel/gyro stay suspended without it. */
	struct sensor_value odr = { .val1 = 100, .val2 = 0 };

	sensor_attr_set(bmi270, SENSOR_CHAN_ACCEL_XYZ,
			SENSOR_ATTR_SAMPLING_FREQUENCY, &odr);
	sensor_attr_set(bmi270, SENSOR_CHAN_GYRO_XYZ,
			SENSOR_ATTR_SAMPLING_FREQUENCY, &odr);

	while (1) {
		int rc = sensor_sample_fetch(bmi270);

		if (rc) {
			printk("fetch err %d\n", rc);
			k_sleep(K_MSEC(500));
			continue;
		}

		struct sensor_value acc[3];
		struct sensor_value gyr[3];

		sensor_channel_get(bmi270, SENSOR_CHAN_ACCEL_XYZ, acc);
		sensor_channel_get(bmi270, SENSOR_CHAN_GYRO_XYZ, gyr);

		printk("accel: x=%d.%06d y=%d.%06d z=%d.%06d  "
		       "gyro: x=%d.%06d y=%d.%06d z=%d.%06d\n",
		       acc[0].val1, acc[0].val2, acc[1].val1, acc[1].val2,
		       acc[2].val1, acc[2].val2,
		       gyr[0].val1, gyr[0].val2, gyr[1].val1, gyr[1].val2,
		       gyr[2].val1, gyr[2].val2);

		k_sleep(K_MSEC(500));
	}

	return 0;
}
