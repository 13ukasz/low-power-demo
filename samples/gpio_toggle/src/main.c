#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>

#define GPIO0_NODE DT_NODELABEL(gpio0)
#define GPIO1_NODE DT_NODELABEL(gpio1)

int main(void)
{
	const struct device *gpio0 = DEVICE_DT_GET(GPIO0_NODE);
	const struct device *gpio1 = DEVICE_DT_GET(GPIO1_NODE);

	/* P0.08 = I2C1_SDA, P1.08 = I2C1_SCL - continuity check under the MCU */
	gpio_pin_configure(gpio0, 8, GPIO_OUTPUT_ACTIVE);
	gpio_pin_configure(gpio1, 8, GPIO_OUTPUT_ACTIVE);

	while (1) {
		gpio_pin_toggle(gpio0, 8);
		gpio_pin_toggle(gpio1, 8);
		k_busy_wait(5000000);
	}

	return 0;
}
