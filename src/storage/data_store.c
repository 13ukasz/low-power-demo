#include <zephyr/kernel.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/fs/nvs.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/logging/log.h>
#include <string.h>

#include "data_store.h"

LOG_MODULE_REGISTER(data_store, LOG_LEVEL_INF);

/* ── NVS keys ────────────────────────────────────────────────────
 * IDs 1-64  : ENV samples (circular)
 * ID  65    : env write index (persisted for reboot recovery)
 */
#define ENV_NVS_ID_BASE    1U
#define ENV_NVS_META_ID   65U

/* ── IMU ring buffer ─────────────────────────────────────────── */
static struct imu_sample imu_buf[IMU_BUF_CAPACITY];
static uint32_t imu_write_idx;    /* next write slot              */
static uint32_t imu_total;        /* total samples ever written   */
static K_MUTEX_DEFINE(imu_mutex);

/* ── NVS state ───────────────────────────────────────────────── */
static struct nvs_fs nvs_store;
static uint16_t     env_write_idx;   /* next slot to write (0-based mod ENV_NVS_MAX) */
static uint16_t     env_count;       /* samples currently stored   */
static K_MUTEX_DEFINE(env_mutex);

/* ── Init ────────────────────────────────────────────────────── */
int data_store_init(void)
{
	/* IMU ring buffer starts empty */
	imu_write_idx = 0;
	imu_total     = 0;

	/* Mount NVS on storage_partition */
	nvs_store.flash_device = FIXED_PARTITION_DEVICE(storage_partition);
	if (!device_is_ready(nvs_store.flash_device)) {
		LOG_ERR("Flash device not ready");
		return -ENODEV;
	}

	nvs_store.offset = FIXED_PARTITION_OFFSET(storage_partition);

	struct flash_pages_info page_info;
	int rc = flash_get_page_info_by_offs(nvs_store.flash_device,
					     nvs_store.offset, &page_info);
	if (rc) {
		LOG_ERR("flash_get_page_info failed (%d)", rc);
		return rc;
	}

	nvs_store.sector_size  = (uint16_t)page_info.size;
	nvs_store.sector_count = (uint16_t)(FIXED_PARTITION_SIZE(storage_partition)
					    / page_info.size);

	rc = nvs_mount(&nvs_store);
	if (rc) {
		LOG_ERR("nvs_mount failed (%d)", rc);
		return rc;
	}

	/* Recover env_write_idx from NVS meta */
	uint16_t meta[2] = {0, 0};  /* [write_idx, count] */
	ssize_t nr = nvs_read(&nvs_store, ENV_NVS_META_ID, meta, sizeof(meta));
	if (nr == sizeof(meta)) {
		env_write_idx = meta[0];
		env_count     = meta[1];
		LOG_INF("NVS: recovered %u ENV samples (next slot %u)",
			env_count, env_write_idx);
	} else {
		env_write_idx = 0;
		env_count     = 0;
		LOG_INF("NVS: fresh start");
	}

	return 0;
}

void data_store_clear(void)
{
	k_mutex_lock(&imu_mutex, K_FOREVER);
	imu_write_idx = 0;
	imu_total     = 0;
	memset(imu_buf, 0, sizeof(imu_buf));
	k_mutex_unlock(&imu_mutex);

	k_mutex_lock(&env_mutex, K_FOREVER);
	nvs_clear(&nvs_store);
	/* Re-mount after clear */
	nvs_mount(&nvs_store);
	env_write_idx = 0;
	env_count     = 0;
	k_mutex_unlock(&env_mutex);

	LOG_INF("Storage cleared");
}

/* ── IMU ring buffer ─────────────────────────────────────────── */

void data_store_imu_push(const struct imu_sample *s)
{
	k_mutex_lock(&imu_mutex, K_FOREVER);
	imu_buf[imu_write_idx] = *s;
	imu_write_idx = (imu_write_idx + 1U) % IMU_BUF_CAPACITY;
	imu_total++;
	k_mutex_unlock(&imu_mutex);
}

uint32_t data_store_imu_count(void)
{
	k_mutex_lock(&imu_mutex, K_FOREVER);
	uint32_t cnt = (imu_total < IMU_BUF_CAPACITY) ? imu_total : IMU_BUF_CAPACITY;
	k_mutex_unlock(&imu_mutex);
	return cnt;
}

uint32_t data_store_imu_read(uint32_t offset, struct imu_sample *out, uint32_t n)
{
	k_mutex_lock(&imu_mutex, K_FOREVER);

	uint32_t count = (imu_total < IMU_BUF_CAPACITY) ? imu_total : IMU_BUF_CAPACITY;

	if (offset >= count) {
		k_mutex_unlock(&imu_mutex);
		return 0;
	}

	if (n > count - offset) {
		n = count - offset;
	}

	/* Oldest physical index */
	uint32_t oldest = (imu_total > IMU_BUF_CAPACITY) ? imu_write_idx : 0U;

	for (uint32_t i = 0; i < n; i++) {
		uint32_t phys = (oldest + offset + i) % IMU_BUF_CAPACITY;
		out[i] = imu_buf[phys];
	}

	k_mutex_unlock(&imu_mutex);
	return n;
}

void data_store_imu_reset(void)
{
	k_mutex_lock(&imu_mutex, K_FOREVER);
	imu_write_idx = 0;
	imu_total     = 0;
	k_mutex_unlock(&imu_mutex);
}

/* ── ENV NVS ─────────────────────────────────────────────────── */

static void env_save_meta(void)
{
	uint16_t meta[2] = {env_write_idx, env_count};
	nvs_write(&nvs_store, ENV_NVS_META_ID, meta, sizeof(meta));
}

int data_store_env_push(const struct env_sample *s)
{
	k_mutex_lock(&env_mutex, K_FOREVER);

	uint16_t slot = env_write_idx % ENV_NVS_MAX;
	uint16_t nvs_id = (uint16_t)(ENV_NVS_ID_BASE + slot);

	ssize_t rc = nvs_write(&nvs_store, nvs_id, s, sizeof(*s));
	if (rc < 0) {
		LOG_ERR("NVS write failed (%zd)", rc);
		k_mutex_unlock(&env_mutex);
		return (int)rc;
	}

	env_write_idx++;
	if (env_count < ENV_NVS_MAX) {
		env_count++;
	}
	env_save_meta();

	k_mutex_unlock(&env_mutex);
	return 0;
}

uint32_t data_store_env_count(void)
{
	return env_count;
}

uint32_t data_store_env_read(uint32_t offset, struct env_sample *out, uint32_t n)
{
	k_mutex_lock(&env_mutex, K_FOREVER);

	if (offset >= env_count) {
		k_mutex_unlock(&env_mutex);
		return 0;
	}

	if (n > env_count - offset) {
		n = env_count - (uint16_t)offset;
	}

	/* Oldest slot index */
	uint32_t oldest = (env_write_idx > ENV_NVS_MAX)
			  ? (env_write_idx % ENV_NVS_MAX) : 0U;

	uint32_t read = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint16_t slot  = (uint16_t)((oldest + offset + i) % ENV_NVS_MAX);
		uint16_t nvs_id = (uint16_t)(ENV_NVS_ID_BASE + slot);
		ssize_t rc = nvs_read(&nvs_store, nvs_id, &out[i], sizeof(out[i]));
		if (rc != sizeof(out[i])) {
			break;
		}
		read++;
	}

	k_mutex_unlock(&env_mutex);
	return read;
}
