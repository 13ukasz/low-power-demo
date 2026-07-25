#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/shell/shell.h>

/* Whole chip is unpartitioned for this bring-up test - sector 0 is free. */
#define TEST_OFFSET     0
#define TEST_SECTOR_LEN 4096
#define TEST_BUF_LEN    128

#define FLASH_NODE DT_NODELABEL(w25q128jv)

static const struct device *get_flash(const struct shell *sh)
{
	const struct device *dev = DEVICE_DT_GET(FLASH_NODE);

	if (!device_is_ready(dev)) {
		shell_error(sh, "QSPI flash not ready");
		return NULL;
	}

	return dev;
}

static int cmd_flash_write(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);

	const struct device *dev = get_flash(sh);

	if (!dev) {
		return -ENODEV;
	}

	uint8_t buf[TEST_BUF_LEN] = {0};
	size_t len = strlen(argv[1]);

	if (len >= sizeof(buf)) {
		len = sizeof(buf) - 1;
	}
	memcpy(buf, argv[1], len);

	int rc = flash_erase(dev, TEST_OFFSET, TEST_SECTOR_LEN);

	if (rc) {
		shell_error(sh, "erase failed: %d", rc);
		return rc;
	}

	rc = flash_write(dev, TEST_OFFSET, buf, sizeof(buf));
	if (rc) {
		shell_error(sh, "write failed: %d", rc);
		return rc;
	}

	shell_print(sh, "Wrote %u bytes to offset 0x%x", (unsigned)len, TEST_OFFSET);
	return 0;
}

static int cmd_flash_read(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	const struct device *dev = get_flash(sh);

	if (!dev) {
		return -ENODEV;
	}

	uint8_t buf[TEST_BUF_LEN] = {0};
	int rc = flash_read(dev, TEST_OFFSET, buf, sizeof(buf));

	if (rc) {
		shell_error(sh, "read failed: %d", rc);
		return rc;
	}

	buf[sizeof(buf) - 1] = '\0';
	shell_print(sh, "Read from offset 0x%x: \"%s\"", TEST_OFFSET, buf);
	return 0;
}

SHELL_CMD_ARG_REGISTER(flash_write, NULL, "Erase sector 0 and write a string: flash_write <text>",
		       cmd_flash_write, 2, 0);
SHELL_CMD_REGISTER(flash_read, NULL, "Read back the string from sector 0", cmd_flash_read);

int main(void)
{
	const struct device *dev = DEVICE_DT_GET(FLASH_NODE);

	if (!device_is_ready(dev)) {
		printk("QSPI flash not ready\n");
		return -1;
	}

	printk("QSPI flash ready - use 'flash_write <text>' / 'flash_read' at the shell\n");
	return 0;
}
