#pragma once

#include <zephyr/bluetooth/conn.h>

/*
 * Custom BLE service UUIDs
 *
 * Base:    A0B40000-C5A3-F393-E0A9-E50E24DCCA9E
 * Service: A0B40000-...
 * Config:  A0B40001-...   Write / Write-No-Resp
 * Control: A0B40002-...   Write / Write-No-Resp
 * Status:  A0B40003-...   Read  / Notify
 * Data:    A0B40004-...   Notify
 */

/* ── Control commands (written to Control characteristic) ──────
 *
 * 0x01  START_CAPTURE    Begin sensor sampling
 * 0x02  STOP_CAPTURE     Stop sensor sampling
 * 0x03  TRANSFER_IMU     Stream IMU data over BLE (Data char)
 * 0x04  TRANSFER_ENV     Stream ENV data over BLE (Data char)
 * 0x05  CLEAR_ALL        Erase stored data + reset buffers
 */

/* ── Config packet (5 bytes, written to Config characteristic) ─
 *
 * [0]   sensor_mask   (see SENSOR_MASK_* in sensor_manager.h)
 * [1-2] imu_hz        uint16_t LE  (0 = disable IMU)
 * [3-4] env_interval  uint16_t LE  (0 = disable ENV, in seconds)
 */

/* ── Status notification (9 bytes) ────────────────────────────
 *
 * [0]   board_state   0=IDLE 1=CAPTURING 2=TRANSFERRING
 * [1-2] imu_count     uint16_t LE  samples in ring buffer
 * [3]   env_count     uint8_t      samples in NVS (max 64)
 * [4]   imu_hz        uint8_t      active IMU rate (Hz, 0 if stopped)
 * [5]   env_interval  uint8_t      active ENV interval (s, 0 if stopped)
 * [6-7] batt_mv       uint16_t LE  battery voltage in mV, 0xFFFF if gauge unavailable
 * [8]   batt_soc      uint8_t      battery charge 0-100 (%), 0xFF if gauge unavailable
 */

/* ── Data stream packet types ──────────────────────────────────
 *
 * HEADER (first packet of a transfer):
 *   [0]   0xFF
 *   [1]   data_type: 0x01=IMU  0x02=ENV
 *   [2-3] sample_count   uint16_t LE
 *   [4-7] total_bytes    uint32_t LE
 *
 * DATA (one or more per transfer):
 *   [0]   0x01
 *   [1-2] sequence       uint16_t LE
 *   [3..] packed samples (IMU=16B each, ENV=16B each)
 *
 * EOF (last packet):
 *   [0]   0xFE
 */

void ble_service_init(void);
void ble_service_on_connected(struct bt_conn *conn);
void ble_service_on_disconnected(void);
