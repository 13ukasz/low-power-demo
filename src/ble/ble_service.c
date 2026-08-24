#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/logging/log.h>
#include <string.h>

#include "ble_service.h"
#include "sensors/sensor_manager.h"
#include "sensors/battery_gauge.h"
#include "storage/data_store.h"

LOG_MODULE_REGISTER(ble_svc, LOG_LEVEL_INF);

/* MAX17048 battery gauge isn't a Zephyr device (raw i2c_write/read in
 * battery_gauge.c) - it votes directly on the i2c_vdd power domain
 * around the connected window, since build_status_pkt() reads it on
 * every status notify while connected. */
static const struct device *i2c_vdd_dev = DEVICE_DT_GET(DT_NODELABEL(i2c_vdd));

/* ── UUIDs ───────────────────────────────────────────────────── */
#define BT_UUID_LP_SVC_VAL \
	BT_UUID_128_ENCODE(0xA0B40000, 0xC5A3, 0xF393, 0xE0A9, 0xE50E24DCCA9EULL)
#define BT_UUID_LP_CFG_VAL \
	BT_UUID_128_ENCODE(0xA0B40001, 0xC5A3, 0xF393, 0xE0A9, 0xE50E24DCCA9EULL)
#define BT_UUID_LP_CTRL_VAL \
	BT_UUID_128_ENCODE(0xA0B40002, 0xC5A3, 0xF393, 0xE0A9, 0xE50E24DCCA9EULL)
#define BT_UUID_LP_STATUS_VAL \
	BT_UUID_128_ENCODE(0xA0B40003, 0xC5A3, 0xF393, 0xE0A9, 0xE50E24DCCA9EULL)
#define BT_UUID_LP_DATA_VAL \
	BT_UUID_128_ENCODE(0xA0B40004, 0xC5A3, 0xF393, 0xE0A9, 0xE50E24DCCA9EULL)

static struct bt_uuid_128 svc_uuid    = BT_UUID_INIT_128(BT_UUID_LP_SVC_VAL);
static struct bt_uuid_128 cfg_uuid    = BT_UUID_INIT_128(BT_UUID_LP_CFG_VAL);
static struct bt_uuid_128 ctrl_uuid   = BT_UUID_INIT_128(BT_UUID_LP_CTRL_VAL);
static struct bt_uuid_128 status_uuid = BT_UUID_INIT_128(BT_UUID_LP_STATUS_VAL);
static struct bt_uuid_128 data_uuid   = BT_UUID_INIT_128(BT_UUID_LP_DATA_VAL);

/* ── Connection state ────────────────────────────────────────── */
static struct bt_conn *current_conn;
static bool            status_notif_enabled;
static bool            data_notif_enabled;

/* ── Transfer state ──────────────────────────────────────────── */
typedef enum {
	BOARD_IDLE         = 0,
	BOARD_CAPTURING    = 1,
	BOARD_TRANSFERRING = 2,
} board_state_t;

static volatile board_state_t board_state = BOARD_IDLE;

/* ── Connection parameter profiles ───────────────────────────────
 * Radio current scales ~exponentially with connInterval (Tosi et al.,
 * see docs/low_power_optimization_plan.md). Fast params are only
 * needed while BOARD_TRANSFERRING; the rest of the connection's
 * lifetime (idle or capturing-only) uses the slow profile.
 */
static const struct bt_le_conn_param conn_param_fast = {
	.interval_min = 6,    /* 7.5 ms */
	.interval_max = 12,   /* 15 ms  */
	.latency      = 0,
	.timeout      = 400,  /* 4 s supervision */
};

static const struct bt_le_conn_param conn_param_slow = {
	.interval_min = 80,   /* 100 ms */
	.interval_max = 160,  /* 200 ms */
	.latency      = 4,    /* up to ~1s effective interval when skipped */
	.timeout      = 1000, /* 10 s supervision */
};

#define XFER_TYPE_IMU 0x01U
#define XFER_TYPE_ENV 0x02U
static volatile uint8_t xfer_type;

/* ── Transfer thread ─────────────────────────────────────────── */
#define XFER_STACK_SIZE  2048
#define XFER_PRIORITY    4

K_THREAD_STACK_DEFINE(xfer_stack, XFER_STACK_SIZE);
static struct k_thread xfer_thread;
static K_SEM_DEFINE(xfer_sem, 0, 1);

/* Attribute pointers (resolved after GATT service is registered) */
static const struct bt_gatt_attr *status_attr;
static const struct bt_gatt_attr *data_attr;

/* ── Helpers ─────────────────────────────────────────────────── */

#define STATUS_PKT_LEN 9

static void build_status_pkt(uint8_t pkt[STATUS_PKT_LEN])
{
	struct capture_config cfg;
	sensor_manager_get_config(&cfg);

	uint16_t batt_mv;
	uint8_t  batt_soc;

	if (battery_gauge_read(&batt_mv, &batt_soc) != 0) {
		/* Sentinel: gauge unavailable/unreadable this cycle. */
		batt_mv  = 0xFFFFU;
		batt_soc = 0xFFU;
	}

	pkt[0] = (uint8_t)board_state;
	pkt[1] = (uint8_t)(data_store_imu_count() & 0xFFU);
	pkt[2] = (uint8_t)(data_store_imu_count() >> 8U);
	pkt[3] = (uint8_t)data_store_env_count();
	pkt[4] = (uint8_t)(board_state == BOARD_CAPTURING ? cfg.imu_hz : 0U);
	pkt[5] = (uint8_t)(board_state == BOARD_CAPTURING ? cfg.env_interval_s : 0U);
	pkt[6] = (uint8_t)(batt_mv & 0xFFU);
	pkt[7] = (uint8_t)(batt_mv >> 8U);
	pkt[8] = batt_soc;
}

static void send_status_notify(void)
{
	if (!status_notif_enabled || !current_conn || !status_attr) {
		return;
	}

	uint8_t pkt[STATUS_PKT_LEN];

	build_status_pkt(pkt);
	bt_gatt_notify(current_conn, status_attr, pkt, sizeof(pkt));
}

/* Retry on ENOMEM — TX pool exhausted temporarily. */
static int notify_data_pkt(const void *data, uint16_t len)
{
	for (int i = 0; i < 20; i++) {
		if (!current_conn) {
			return -ENOTCONN;
		}
		int rc = bt_gatt_notify(current_conn, data_attr, data, len);

		if (rc == 0) {
			return 0;
		}
		if (rc == -ENOMEM) {
			k_msleep(10);
			continue;
		}
		return rc;
	}
	return -ETIMEDOUT;
}

/* ── Transfer thread function ────────────────────────────────── */

static void xfer_thread_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	while (1) {
		k_sem_take(&xfer_sem, K_FOREVER);

		if (!current_conn || !data_notif_enabled) {
			board_state = sensor_manager_is_running()
				      ? BOARD_CAPTURING : BOARD_IDLE;
			send_status_notify();
			continue;
		}

		uint8_t  type = xfer_type;
		uint32_t count = (type == XFER_TYPE_IMU)
				 ? data_store_imu_count()
				 : data_store_env_count();
		size_t   sample_sz = (type == XFER_TYPE_IMU)
				     ? sizeof(struct imu_sample)
				     : sizeof(struct env_sample);
		uint32_t total_bytes = count * sample_sz;

		LOG_INF("Transfer %s: %u samples (%u bytes)",
			(type == XFER_TYPE_IMU) ? "IMU" : "ENV",
			count, total_bytes);

		/* ── HEADER ──────────────────────────────────────── */
		uint8_t hdr[8] = {
			0xFFU,
			type,
			(uint8_t)(count & 0xFFU),
			(uint8_t)(count >> 8U),
			(uint8_t)(total_bytes & 0xFFU),
			(uint8_t)((total_bytes >> 8U)  & 0xFFU),
			(uint8_t)((total_bytes >> 16U) & 0xFFU),
			(uint8_t)((total_bytes >> 24U) & 0xFFU),
		};

		if (notify_data_pkt(hdr, sizeof(hdr)) < 0) {
			LOG_ERR("Header send failed");
			goto xfer_done;
		}
		k_msleep(20);

		/* ── DATA packets ────────────────────────────────── */
		uint16_t mtu         = bt_gatt_get_mtu(current_conn);
		uint16_t max_payload = mtu - 3U;   /* ATT overhead */
		uint16_t hdr_len     = 3U;         /* type(1) + seq(2) */
		uint16_t data_per_pkt = max_payload - hdr_len;

		uint16_t samples_per_pkt = data_per_pkt / (uint16_t)sample_sz;
		if (samples_per_pkt == 0) {
			/* MTU too small — need MTU negotiation before transfer */
			LOG_ERR("MTU %u too small for sample size %zu (need >%u)",
				mtu, sample_sz, hdr_len + (uint16_t)sample_sz + 3U);
			goto xfer_done;
		}

		uint8_t pkt_buf[247];   /* max ATT payload */
		uint16_t seq = 0;
		uint32_t sent_samples = 0;
		bool error = false;

		/* Temporary read buffer big enough for one packet's worth */
		union {
			struct imu_sample imu[16];
			struct env_sample env[16];  /* same size as IMU now (16B each) */
		} batch;

		while (sent_samples < count && board_state == BOARD_TRANSFERRING) {
			uint32_t to_read = MIN(samples_per_pkt, count - sent_samples);
			uint32_t got;

			if (type == XFER_TYPE_IMU) {
				got = data_store_imu_read(sent_samples,
							  batch.imu, to_read);
			} else {
				got = data_store_env_read(sent_samples,
							  batch.env, to_read);
			}

			if (got == 0) {
				break;
			}

			uint16_t payload_sz = (uint16_t)(got * sample_sz);

			pkt_buf[0] = 0x01U;
			pkt_buf[1] = (uint8_t)(seq & 0xFFU);
			pkt_buf[2] = (uint8_t)(seq >> 8U);
			memcpy(&pkt_buf[hdr_len], &batch, payload_sz);

			if (notify_data_pkt(pkt_buf, hdr_len + payload_sz) < 0) {
				LOG_ERR("Data pkt %u failed", seq);
				error = true;
				break;
			}

			sent_samples += got;
			seq++;
			k_msleep(5);
		}

		if (!error && board_state == BOARD_TRANSFERRING) {
			/* ── EOF ─────────────────────────────────────── */
			uint8_t eof = 0xFEU;
			notify_data_pkt(&eof, 1);
			LOG_INF("Transfer done: %u samples, %u pkts", sent_samples, seq);
		}

xfer_done:
		board_state = sensor_manager_is_running()
			      ? BOARD_CAPTURING : BOARD_IDLE;
		if (current_conn) {
			bt_conn_le_param_update(current_conn, &conn_param_slow);
		}
		send_status_notify();
	}
}

/* ── GATT callbacks ──────────────────────────────────────────── */

static ssize_t cfg_write(struct bt_conn *conn,
			 const struct bt_gatt_attr *attr,
			 const void *buf, uint16_t len,
			 uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);

	if (len < 5U) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	const uint8_t *p = buf;
	struct capture_config cfg = {
		.sensor_mask    = p[0],
		.imu_hz         = (uint16_t)(p[1] | (p[2] << 8)),
		.env_interval_s = (uint16_t)(p[3] | (p[4] << 8)),
	};

	sensor_manager_configure(&cfg);
	send_status_notify();
	return (ssize_t)len;
}

#define CMD_START_CAPTURE  0x01U
#define CMD_STOP_CAPTURE   0x02U
#define CMD_TRANSFER_IMU   0x03U
#define CMD_TRANSFER_ENV   0x04U
#define CMD_CLEAR_ALL      0x05U

static ssize_t ctrl_write(struct bt_conn *conn,
			  const struct bt_gatt_attr *attr,
			  const void *buf, uint16_t len,
			  uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);

	if (len < 1U) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	uint8_t cmd = ((const uint8_t *)buf)[0];

	switch (cmd) {
	case CMD_START_CAPTURE:
		if (board_state == BOARD_IDLE) {
			sensor_manager_start();
			board_state = BOARD_CAPTURING;
			LOG_INF("Capture started via BLE");
		} else {
			LOG_WRN("START ignored: state=%d", board_state);
		}
		break;

	case CMD_STOP_CAPTURE:
		if (board_state == BOARD_CAPTURING) {
			sensor_manager_stop();
			data_store_imu_flush();
			board_state = BOARD_IDLE;
			LOG_INF("Capture stopped via BLE");
		}
		break;

	case CMD_TRANSFER_IMU:
	case CMD_TRANSFER_ENV:
		if (board_state != BOARD_TRANSFERRING) {
			if (!data_notif_enabled) {
				LOG_WRN("Enable Data notifications first");
				break;
			}
			xfer_type   = (cmd == CMD_TRANSFER_IMU)
				      ? XFER_TYPE_IMU : XFER_TYPE_ENV;
			board_state = BOARD_TRANSFERRING;
			bt_conn_le_param_update(conn, &conn_param_fast);
			k_sem_give(&xfer_sem);
			LOG_INF("Transfer %s requested",
				(xfer_type == XFER_TYPE_IMU) ? "IMU" : "ENV");
		} else {
			LOG_WRN("Transfer already in progress");
		}
		break;

	case CMD_CLEAR_ALL:
		sensor_manager_stop();
		data_store_clear();
		board_state = BOARD_IDLE;
		LOG_INF("Storage cleared via BLE");
		break;

	default:
		LOG_WRN("Unknown cmd: 0x%02X", cmd);
		break;
	}

	send_status_notify();
	return (ssize_t)len;
}

static ssize_t status_read(struct bt_conn *conn,
			   const struct bt_gatt_attr *attr,
			   void *buf, uint16_t len, uint16_t offset)
{
	uint8_t pkt[STATUS_PKT_LEN];

	build_status_pkt(pkt);
	return bt_gatt_attr_read(conn, attr, buf, len, offset, pkt, sizeof(pkt));
}

static void status_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	status_notif_enabled = (value == BT_GATT_CCC_NOTIFY);
	LOG_INF("Status notify: %s", status_notif_enabled ? "ON" : "OFF");
}

static void data_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	data_notif_enabled = (value == BT_GATT_CCC_NOTIFY);
	LOG_INF("Data notify: %s", data_notif_enabled ? "ON" : "OFF");
}

/* ── GATT service definition ─────────────────────────────────── */
/*
 * Attribute index map:
 *  [0]  primary service
 *  [1]  cfg declaration
 *  [2]  cfg value              ← cfg write
 *  [3]  ctrl declaration
 *  [4]  ctrl value             ← ctrl write
 *  [5]  status declaration
 *  [6]  status value           ← status_attr
 *  [7]  status CCC
 *  [8]  data declaration
 *  [9]  data value             ← data_attr
 *  [10] data CCC
 */
BT_GATT_SERVICE_DEFINE(lp_svc,
	BT_GATT_PRIMARY_SERVICE(&svc_uuid),

	BT_GATT_CHARACTERISTIC(&cfg_uuid.uuid,
		BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
		BT_GATT_PERM_WRITE,
		NULL, cfg_write, NULL),

	BT_GATT_CHARACTERISTIC(&ctrl_uuid.uuid,
		BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
		BT_GATT_PERM_WRITE,
		NULL, ctrl_write, NULL),

	BT_GATT_CHARACTERISTIC(&status_uuid.uuid,
		BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
		BT_GATT_PERM_READ,
		status_read, NULL, NULL),
	BT_GATT_CCC(status_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	BT_GATT_CHARACTERISTIC(&data_uuid.uuid,
		BT_GATT_CHRC_NOTIFY,
		BT_GATT_PERM_NONE,
		NULL, NULL, NULL),
	BT_GATT_CCC(data_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

/* ── Public API ──────────────────────────────────────────────── */

void ble_service_init(void)
{
	status_attr = &lp_svc.attrs[6];
	data_attr   = &lp_svc.attrs[9];

	k_thread_create(&xfer_thread, xfer_stack, XFER_STACK_SIZE,
			xfer_thread_fn, NULL, NULL, NULL,
			XFER_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&xfer_thread, "ble_xfer");

	LOG_INF("BLE service init OK");
}

void ble_service_on_connected(struct bt_conn *conn)
{
	current_conn = bt_conn_ref(conn);

	/* Resume the i2c_vdd domain before the first status read below -
	 * battery_gauge_read() needs the MAX17048 powered. */
	pm_device_runtime_get(i2c_vdd_dev);

	/* Chip is powered continuously (not gated by i2c_vdd) but sits in
	 * CONFIG.SLEEP the rest of the time - wake it before the read
	 * below can get a fresh conversion. */
	battery_gauge_wake();

	/* Default to the slow profile - fast params are only requested for
	 * the duration of an actual bulk transfer (see ctrl_write()).
	 * iOS Central initiates MTU exchange automatically — no action needed here. */
	bt_conn_le_param_update(current_conn, &conn_param_slow);

	send_status_notify();
	LOG_INF("BLE connected");
}

void ble_service_on_disconnected(void)
{
	if (current_conn) {
		bt_conn_unref(current_conn);
		current_conn = NULL;
	}

	status_notif_enabled = false;
	data_notif_enabled   = false;

	/* Stop capture on disconnect - gate on actual sensor state, not
	 * board_state. A disconnect while BOARD_TRANSFERRING (transfer
	 * requested mid-capture, then dropped before xfer_done ran) used
	 * to skip this entirely, leaving the IMU thread sampling forever
	 * in the background with no BLE-visible indication. */
	if (sensor_manager_is_running()) {
		sensor_manager_stop();
		data_store_imu_flush();
	}
	board_state = BOARD_IDLE;

	/* Back to sleep until the next connection reads it again - covers
	 * both the advertising window and System OFF, chip is powered the
	 * whole time either way. Must happen BEFORE the domain put() below,
	 * not after - sensor_manager_stop() above already dropped IMU/ENV's
	 * own domain claims, so this function's own get() (on_connected())
	 * is very likely the last one standing. Releasing it first would cut
	 * the I2C pull-ups out from under this write, same failure mode the
	 * i2c_vdd_dev comment on battery_gauge_init() already warns about -
	 * set_sleep() would silently NACK (-5) and the gauge would be left
	 * actively converting (never asleep) for the entire disconnected/
	 * System-OFF window instead. */
	battery_gauge_sleep();

	/* Release the vote taken in ble_service_on_connected(). */
	pm_device_runtime_put(i2c_vdd_dev);

	LOG_INF("BLE disconnected");
}
