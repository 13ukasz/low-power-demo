#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/logging/log.h>
#include <string.h>

#include "ble_transfer.h"

LOG_MODULE_REGISTER(ble_transfer, LOG_LEVEL_DBG);

/* ── UUIDs ──────────────────────────────────────────────────────────────────
 *
 *  Service  1234FEF0-1234-1234-1234-123456789012
 *  Control  1234FEF1-1234-1234-1234-123456789012  (Write | Write-No-Resp)
 *  Status   1234FEF2-1234-1234-1234-123456789012  (Read | Notify)
 *  Data     1234FEF3-1234-1234-1234-123456789012  (Notify)
 */
#define BT_UUID_SENSOR_SVC_VAL \
	BT_UUID_128_ENCODE(0x1234FEF0, 0x1234, 0x1234, 0x1234, 0x123456789012ULL)
#define BT_UUID_CTRL_VAL \
	BT_UUID_128_ENCODE(0x1234FEF1, 0x1234, 0x1234, 0x1234, 0x123456789012ULL)
#define BT_UUID_STATUS_VAL \
	BT_UUID_128_ENCODE(0x1234FEF2, 0x1234, 0x1234, 0x1234, 0x123456789012ULL)
#define BT_UUID_DATA_VAL \
	BT_UUID_128_ENCODE(0x1234FEF3, 0x1234, 0x1234, 0x1234, 0x123456789012ULL)

static struct bt_uuid_128 sensor_svc_uuid = BT_UUID_INIT_128(BT_UUID_SENSOR_SVC_VAL);
static struct bt_uuid_128 ctrl_uuid       = BT_UUID_INIT_128(BT_UUID_CTRL_VAL);
static struct bt_uuid_128 status_uuid     = BT_UUID_INIT_128(BT_UUID_STATUS_VAL);
static struct bt_uuid_128 data_uuid       = BT_UUID_INIT_128(BT_UUID_DATA_VAL);

/* ── Data buffer ─────────────────────────────────────────────────────────── */
static struct sensor_sample mock_buf[MOCK_SAMPLE_COUNT];
static uint16_t             sample_count;

/* ── Transfer state ──────────────────────────────────────────────────────── */
typedef enum {
	STATE_IDLE    = 0,
	STATE_RUNNING,
	STATE_DONE,
} xfer_state_t;

static volatile xfer_state_t xfer_state;
static struct bt_conn       *current_conn;
static bool                  data_notif_enabled;
static bool                  status_notif_enabled;

/* ── Packet constants ────────────────────────────────────────────────────── */
#define PKT_HEADER       0xFFU
#define PKT_DATA         0x01U
#define PKT_EOF          0xFEU

#define MAX_NOTIF_BYTES  20U   /* conservative: default ATT MTU 23 - 3 overhead */
#define PKT_HDR_FIXED    3U    /* type(1) + seq(2) */
#define PKT_PAYLOAD_LEN  (MAX_NOTIF_BYTES - PKT_HDR_FIXED)   /* 17 bytes */

/* ── Transfer thread ─────────────────────────────────────────────────────── */
#define XFER_STACK_SIZE 1024
#define XFER_PRIORITY   5

K_THREAD_STACK_DEFINE(xfer_stack, XFER_STACK_SIZE);
static struct k_thread xfer_thread;
static K_SEM_DEFINE(xfer_sem, 0, 1);

/*
 * Attribute indices in sensor_svc.attrs[]:
 *  [0]  primary service
 *  [1]  ctrl  declaration
 *  [2]  ctrl  value
 *  [3]  status declaration
 *  [4]  status value          <── status_val_attr
 *  [5]  status CCC
 *  [6]  data  declaration
 *  [7]  data  value           <── data_val_attr
 *  [8]  data  CCC
 */
static const struct bt_gatt_attr *data_val_attr;
static const struct bt_gatt_attr *status_val_attr;

/* ── GATT callbacks ──────────────────────────────────────────────────────── */
static ssize_t ctrl_write(struct bt_conn *conn,
			  const struct bt_gatt_attr *attr,
			  const void *buf, uint16_t len,
			  uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);

	if (len < 1) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	uint8_t cmd = ((const uint8_t *)buf)[0];

	switch (cmd) {
	case 0x01: /* START_TRANSFER */
		if (xfer_state == STATE_IDLE && data_notif_enabled) {
			LOG_INF("Transfer start, samples: %u", sample_count);
			xfer_state = STATE_RUNNING;
			k_sem_give(&xfer_sem);
		} else {
			LOG_WRN("Cannot start: state=%d notif=%d", xfer_state, data_notif_enabled);
		}
		break;

	case 0x02: /* CLEAR_BUFFER */
		LOG_INF("Buffer cleared");
		xfer_state   = STATE_IDLE;
		sample_count = 0U;
		break;

	default:
		LOG_WRN("Unknown ctrl cmd: 0x%02X", cmd);
		break;
	}

	return (ssize_t)len;
}

static ssize_t status_read(struct bt_conn *conn,
			   const struct bt_gatt_attr *attr,
			   void *buf, uint16_t len, uint16_t offset)
{
	struct {
		uint16_t sample_count;
		uint8_t  transfer_active;
	} __packed st = {
		.sample_count    = sample_count,
		.transfer_active = (xfer_state == STATE_RUNNING) ? 1U : 0U,
	};

	return bt_gatt_attr_read(conn, attr, buf, len, offset, &st, sizeof(st));
}

static void data_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	data_notif_enabled = (value == BT_GATT_CCC_NOTIFY);
	LOG_INF("Data notifications %s", data_notif_enabled ? "ON" : "OFF");
}

static void status_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	status_notif_enabled = (value == BT_GATT_CCC_NOTIFY);
	LOG_INF("Status notifications %s", status_notif_enabled ? "ON" : "OFF");
}

/* ── GATT service ────────────────────────────────────────────────────────── */
BT_GATT_SERVICE_DEFINE(sensor_svc,
	BT_GATT_PRIMARY_SERVICE(&sensor_svc_uuid),

	/* [1][2] Control */
	BT_GATT_CHARACTERISTIC(&ctrl_uuid.uuid,
		BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
		BT_GATT_PERM_WRITE,
		NULL, ctrl_write, NULL),

	/* [3][4][5] Status */
	BT_GATT_CHARACTERISTIC(&status_uuid.uuid,
		BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
		BT_GATT_PERM_READ,
		status_read, NULL, NULL),
	BT_GATT_CCC(status_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	/* [6][7][8] Data */
	BT_GATT_CHARACTERISTIC(&data_uuid.uuid,
		BT_GATT_CHRC_NOTIFY,
		BT_GATT_PERM_NONE,
		NULL, NULL, NULL),
	BT_GATT_CCC(data_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

/* ── Helpers ─────────────────────────────────────────────────────────────── */
static void notify_status_update(void)
{
	if (!status_notif_enabled || !current_conn) {
		return;
	}
	struct {
		uint16_t sample_count;
		uint8_t  transfer_active;
	} __packed st = {
		.sample_count    = sample_count,
		.transfer_active = (xfer_state == STATE_RUNNING) ? 1U : 0U,
	};
	bt_gatt_notify(current_conn, status_val_attr, &st, sizeof(st));
}

/* Retry on ENOMEM — BLE TX pool temporarily exhausted. */
static int notify_data(const void *data, uint16_t len)
{
	for (int i = 0; i < 20; i++) {
		if (!current_conn) {
			return -ENOTCONN;
		}
		int ret = bt_gatt_notify(current_conn, data_val_attr, data, len);

		if (ret == 0) {
			return 0;
		}
		if (ret == -ENOMEM) {
			k_msleep(15);
			continue;
		}
		return ret;
	}
	return -ETIMEDOUT;
}

/* ── Transfer thread ─────────────────────────────────────────────────────── */
static void xfer_thread_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	while (1) {
		k_sem_take(&xfer_sem, K_FOREVER);

		if (!current_conn || !data_notif_enabled) {
			xfer_state = STATE_IDLE;
			continue;
		}

		uint32_t total_bytes = (uint32_t)sample_count * sizeof(struct sensor_sample);

		/* ── HEADER ──────────────────────────────────────────────── */
		uint8_t hdr[5] = {
			PKT_HEADER,
			(uint8_t)(sample_count & 0xFFU),
			(uint8_t)(sample_count >> 8U),
			(uint8_t)(total_bytes & 0xFFU),
			(uint8_t)(total_bytes >> 8U),
		};

		if (notify_data(hdr, sizeof(hdr)) < 0) {
			LOG_ERR("Header send failed");
			xfer_state = STATE_IDLE;
			notify_status_update();
			continue;
		}
		k_msleep(20);

		/* ── DATA packets ────────────────────────────────────────── */
		const uint8_t *src   = (const uint8_t *)mock_buf;
		uint32_t       sent  = 0U;
		uint16_t       seq   = 0U;
		bool           error = false;

		while (sent < total_bytes && xfer_state == STATE_RUNNING) {
			uint32_t remaining = total_bytes - sent;
			uint8_t  chunk     = (uint8_t)MIN(remaining, (uint32_t)PKT_PAYLOAD_LEN);
			uint8_t  pkt[MAX_NOTIF_BYTES];

			pkt[0] = PKT_DATA;
			pkt[1] = (uint8_t)(seq & 0xFFU);
			pkt[2] = (uint8_t)(seq >> 8U);
			memcpy(&pkt[PKT_HDR_FIXED], src + sent, chunk);

			if (notify_data(pkt, PKT_HDR_FIXED + chunk) < 0) {
				LOG_ERR("Data pkt %u failed", seq);
				error = true;
				break;
			}

			sent += chunk;
			seq++;
			/* Give BLE stack time for connection events. */
			k_msleep(10);
		}

		/* ── EOF ─────────────────────────────────────────────────── */
		if (!error && xfer_state == STATE_RUNNING) {
			uint8_t eof[1] = { PKT_EOF };
			notify_data(eof, sizeof(eof));
			xfer_state = STATE_DONE;
			LOG_INF("Transfer done: %u bytes, %u pkts", total_bytes, seq);
		} else {
			xfer_state = STATE_IDLE;
		}

		notify_status_update();
	}
}

/* ── Public API ──────────────────────────────────────────────────────────── */
void ble_transfer_generate_mock_data(void)
{
	for (int i = 0; i < MOCK_SAMPLE_COUNT; i++) {
		mock_buf[i].timestamp_ms = (uint32_t)i * 100U;
		/* Simple sawtooth pattern scaled x10 */
		mock_buf[i].value = (int16_t)((i % 20) * 10 - 100);
	}
	sample_count = MOCK_SAMPLE_COUNT;
	LOG_INF("Mock data ready: %u samples (%u bytes)",
		sample_count,
		(unsigned int)(sample_count * sizeof(struct sensor_sample)));
}

void ble_transfer_on_connect(struct bt_conn *conn)
{
	current_conn = bt_conn_ref(conn);
}

void ble_transfer_on_disconnect(void)
{
	if (current_conn) {
		bt_conn_unref(current_conn);
		current_conn = NULL;
	}
	data_notif_enabled   = false;
	status_notif_enabled = false;
	xfer_state           = STATE_IDLE;
}

void ble_transfer_init(void)
{
	data_val_attr   = &sensor_svc.attrs[7];
	status_val_attr = &sensor_svc.attrs[4];

	k_thread_create(&xfer_thread, xfer_stack, XFER_STACK_SIZE,
			xfer_thread_fn, NULL, NULL, NULL,
			XFER_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&xfer_thread, "ble_xfer");

	LOG_INF("BLE transfer service init OK");
}
