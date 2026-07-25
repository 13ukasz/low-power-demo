#pragma once

#include <zephyr/bluetooth/conn.h>
#include <stdint.h>

#define MOCK_SAMPLE_COUNT 50

/*
 * 6-byte packed sensor sample.
 * Little-endian on Cortex-M4 (nrf52840) — matches what iOS receives directly.
 */
struct sensor_sample {
	uint32_t timestamp_ms; /* ms since boot */
	int16_t  value;        /* mock sensor value */
} __packed;

void ble_transfer_init(void);
void ble_transfer_generate_mock_data(void);
void ble_transfer_on_connect(struct bt_conn *conn);
void ble_transfer_on_disconnect(void);
