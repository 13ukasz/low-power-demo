#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/logging/log.h>

#include "ble/ble_service.h"
#include "sensors/sensor_manager.h"
#include "sensors/battery_gauge.h"
#include "storage/data_store.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/* ── Advertising data ────────────────────────────────────────── */

static const uint8_t svc_uuid_adv[] = {
	BT_UUID_128_ENCODE(0xA0B40000, 0xC5A3, 0xF393, 0xE0A9, 0xE50E24DCCA9EULL)
};

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA(BT_DATA_UUID128_ALL, svc_uuid_adv, sizeof(svc_uuid_adv)),
};

static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE,
		CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

/* ── BLE connection callbacks ────────────────────────────────── */

static void on_connected(struct bt_conn *conn, uint8_t err)
{
	if (err) {
		LOG_ERR("Connect failed (err %d)", err);
		return;
	}
	LOG_INF("Connected");
	ble_service_on_connected(conn);
}

static void on_disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_INF("Disconnected (reason 0x%02X)", reason);
	ble_service_on_disconnected();

	int rc = bt_le_adv_start(BT_LE_ADV_CONN, ad, ARRAY_SIZE(ad),
				 sd, ARRAY_SIZE(sd));
	if (rc) {
		LOG_ERR("Adv restart failed (%d)", rc);
	}
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected    = on_connected,
	.disconnected = on_disconnected,
};

/* ── Entry point ─────────────────────────────────────────────── */

int main(void)
{
	LOG_INF("=== Low-Power Demo ===");

	int rc = data_store_init();
	if (rc) {
		LOG_ERR("Storage init failed (%d)", rc);
	}

	rc = sensor_manager_init();
	if (rc) {
		LOG_ERR("Sensor manager init failed (%d)", rc);
	}

	rc = battery_gauge_init();
	if (rc) {
		LOG_ERR("Battery gauge init failed (%d)", rc);
	}

	rc = bt_enable(NULL);
	if (rc) {
		LOG_ERR("bt_enable failed (%d)", rc);
		return rc;
	}

	ble_service_init();

	rc = bt_le_adv_start(BT_LE_ADV_CONN, ad, ARRAY_SIZE(ad),
			     sd, ARRAY_SIZE(sd));
	if (rc) {
		LOG_ERR("Advertising start failed (%d)", rc);
		return rc;
	}

	LOG_INF("Advertising as '%s'", CONFIG_BT_DEVICE_NAME);

	/* Main thread idles — all work done in sensor/BLE threads */
	while (1) {
		k_sleep(K_SECONDS(30));
	}

	return 0;
}
