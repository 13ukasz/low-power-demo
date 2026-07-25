#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/logging/log.h>

#include "ble_transfer.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/*
 * BT_DATA_BYTES with BT_UUID_128_ENCODE produces a compound literal which is
 * not a compile-time constant in a static initializer. Use a static array instead.
 */
static const uint8_t svc_uuid_adv[] = {
	BT_UUID_128_ENCODE(0x1234FEF0, 0x1234, 0x1234, 0x1234, 0x123456789012ULL)
};

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA(BT_DATA_UUID128_ALL, svc_uuid_adv, sizeof(svc_uuid_adv)),
};

static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE,
		CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static void on_connected(struct bt_conn *conn, uint8_t err)
{
	if (err) {
		LOG_ERR("Connect failed (err %d)", err);
		return;
	}
	LOG_INF("Connected");
	ble_transfer_on_connect(conn);
}

static void on_disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_INF("Disconnected (reason 0x%02X)", reason);
	ble_transfer_on_disconnect();

	int err = bt_le_adv_start(BT_LE_ADV_CONN, ad, ARRAY_SIZE(ad),
				  sd, ARRAY_SIZE(sd));
	if (err) {
		LOG_ERR("Adv restart failed (err %d)", err);
	} else {
		LOG_INF("Advertising restarted");
	}
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected    = on_connected,
	.disconnected = on_disconnected,
};

int main(void)
{
	LOG_INF("=== BLE Data Transfer PoC ===");

	int err = bt_enable(NULL);

	if (err) {
		LOG_ERR("bt_enable failed (err %d)", err);
		return err;
	}

	ble_transfer_init();
	ble_transfer_generate_mock_data();

	err = bt_le_adv_start(BT_LE_ADV_CONN, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
	if (err) {
		LOG_ERR("Advertising start failed (err %d)", err);
		return err;
	}

	LOG_INF("Advertising as '%s'", CONFIG_BT_DEVICE_NAME);

	while (1) {
		k_sleep(K_SECONDS(10));
	}

	return 0;
}
