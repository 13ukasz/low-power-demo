#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/fs/nvs.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
#include <string.h>

#include "data_store.h"

LOG_MODULE_REGISTER(data_store, LOG_LEVEL_INF);

/* ── NVS keys ────────────────────────────────────────────────────
 * IDs 1-64  : ENV samples (circular)
 * ID  65    : env write index (persisted for reboot recovery)
 * ID  66    : IMU flash ring meta (persisted for reboot recovery)
 */
#define ENV_NVS_ID_BASE    1U
#define ENV_NVS_META_ID   65U
#define IMU_NVS_META_ID   66U

/* Persist ENV meta (env_write_idx/env_count) every N pushes instead of
 * every single one - cuts flash program/erase energy and wear (was 2
 * writes/push: sample + meta, every ENV interval). Samples written
 * between meta snapshots aren't lost on an unexpected reset: the boot
 * recovery scan in data_store_init() replays forward from the last
 * snapshot using each sample's own ts_ms to spot genuinely fresh writes.
 */
#define ENV_META_WRITE_INTERVAL 8U

static void env_save_meta(void);

/* ── IMU flash ring geometry ─────────────────────────────────────
 * Reader (bmi270.c) pushes into a double-buffered RAM staging area;
 * a background writer thread drains full buffers to external QSPI
 * flash one sector at a time. Same pattern proven in
 * samples/imu_flash_stream_test (110-116ms erase+write per 4KB sector,
 * no I2C reader stall observed on real hardware).
 */
#define IMU_SECTOR_SAMPLES  256U
#define IMU_SECTOR_BYTES    (IMU_SECTOR_SAMPLES * sizeof(struct imu_sample))

#if DT_NODE_EXISTS(DT_NODELABEL(w25q128jv))
#define IMU_FLASH_NODE          DT_NODELABEL(w25q128jv)
#define IMU_FLASH_PRESENT       1
#define IMU_FLASH_TOTAL_BYTES   (DT_PROP(IMU_FLASH_NODE, size) / 8U)
#define IMU_SECTOR_COUNT        (IMU_FLASH_TOTAL_BYTES / IMU_SECTOR_BYTES)
#else
#define IMU_FLASH_PRESENT       0
#define IMU_SECTOR_COUNT        1U   /* no external flash on this board */
#endif

BUILD_ASSERT(IMU_SECTOR_BYTES == 4096, "sector size assumption drifted");

/* ── IMU double-buffer + flash ring state ────────────────────────── */
static struct imu_sample imu_chunk[2][IMU_SECTOR_SAMPLES];
static uint32_t          imu_idx;      /* fill count of the active chunk */
static int                imu_active;   /* which chunk is being filled: 0/1 */
static K_MUTEX_DEFINE(imu_mutex);

static const struct device *imu_flash_dev;
static uint32_t imu_sector_write_idx;   /* next sector to write on flash  */
static uint32_t imu_sectors_filled;     /* completed sectors, capped      */

static uint32_t imu_ready_idx;
static uint32_t imu_ready_count;
static K_SEM_DEFINE(imu_chunk_ready, 0, 1);
static K_SEM_DEFINE(imu_buf_free_0, 1, 1);
static K_SEM_DEFINE(imu_buf_free_1, 1, 1);
static struct k_sem *imu_buf_free[2] = { &imu_buf_free_0, &imu_buf_free_1 };

#define IMU_WRITER_STACK_SIZE 2048
#define IMU_WRITER_PRIORITY   5

K_THREAD_STACK_DEFINE(imu_writer_stack, IMU_WRITER_STACK_SIZE);
static struct k_thread imu_writer_thread;
static void imu_writer_fn(void *a, void *b, void *c);

/* ── NVS state (ENV samples + both meta records) ─────────────────── */
static struct nvs_fs nvs_store;
static uint16_t     env_write_idx;   /* next slot to write (0-based mod ENV_NVS_MAX) */
static uint16_t     env_count;       /* samples currently stored   */
static K_MUTEX_DEFINE(env_mutex);

/* flash_vdd power domain (see board dts) - w25q128jv cascades its own
 * runtime get/put up to it; this one enable() call is the only place that
 * needs the domain device itself. Same pattern as i2c_vdd in
 * sensor_manager.c. */
#if DT_NODE_HAS_STATUS(DT_NODELABEL(flash_vdd), okay)
static const struct device *flash_vdd_dev = DEVICE_DT_GET(DT_NODELABEL(flash_vdd));
#endif

/* ── Init ────────────────────────────────────────────────────── */
int data_store_init(void)
{
	/* IMU staging buffers start empty */
	imu_active = 0;
	imu_idx    = 0;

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

		/* Replay-tolerant recovery: up to ENV_META_WRITE_INTERVAL-1
		 * samples may have been written after this meta snapshot but
		 * before an unexpected reset. Scan the candidate slots right
		 * after env_write_idx and accept them as long as each one's
		 * ts_ms keeps increasing - that's only true for a genuine
		 * chain of fresh writes, not stale/never-written slots.
		 */
		struct env_sample baseline;
		bool have_baseline = false;

		if (env_count > 0U) {
			uint16_t last_slot = (uint16_t)((env_write_idx - 1U) % ENV_NVS_MAX);
			ssize_t br = nvs_read(&nvs_store, ENV_NVS_ID_BASE + last_slot,
					      &baseline, sizeof(baseline));
			have_baseline = (br == sizeof(baseline));
		}

		uint32_t last_ts   = have_baseline ? baseline.ts_ms : 0U;
		uint16_t recovered = 0U;

		for (uint16_t i = 0; i < ENV_META_WRITE_INTERVAL - 1U; i++) {
			uint16_t cand_slot = (uint16_t)((env_write_idx + i) % ENV_NVS_MAX);
			struct env_sample cand;
			ssize_t cr = nvs_read(&nvs_store, ENV_NVS_ID_BASE + cand_slot,
					      &cand, sizeof(cand));

			if (cr != sizeof(cand)) {
				break;
			}
			if (have_baseline && cand.ts_ms <= last_ts) {
				break;
			}

			last_ts       = cand.ts_ms;
			have_baseline = true;
			recovered++;
		}

		if (recovered > 0U) {
			env_write_idx += recovered;
			env_count = (uint16_t)MIN(env_count + recovered, ENV_NVS_MAX);
			env_save_meta();
			LOG_INF("NVS: replay recovered %u extra ENV sample(s)", recovered);
		}

		LOG_INF("NVS: recovered %u ENV samples (next slot %u)",
			env_count, env_write_idx);
	} else {
		env_write_idx = 0;
		env_count     = 0;
		LOG_INF("NVS: fresh start");
	}

	/* External QSPI flash for IMU ring (board-dependent) */
#if IMU_FLASH_PRESENT
	imu_flash_dev = DEVICE_DT_GET(IMU_FLASH_NODE);
	if (!device_is_ready(imu_flash_dev)) {
		LOG_ERR("QSPI flash not ready");
		imu_flash_dev = NULL;
	}
#else
	imu_flash_dev = NULL;
	LOG_WRN("No external QSPI flash on this board - IMU capacity limited to %u samples",
		2U * IMU_SECTOR_SAMPLES);
#endif

	if (imu_flash_dev) {
		uint32_t imeta[2] = {0, 0};  /* [sector_write_idx, sectors_filled] */
		ssize_t inr = nvs_read(&nvs_store, IMU_NVS_META_ID, imeta, sizeof(imeta));

		if (inr == sizeof(imeta)) {
			imu_sector_write_idx = imeta[0];
			imu_sectors_filled   = imeta[1];
			LOG_INF("QSPI flash: recovered %u IMU sectors (%u samples, next sector %u)",
				imu_sectors_filled,
				imu_sectors_filled * IMU_SECTOR_SAMPLES,
				imu_sector_write_idx);
		} else {
			imu_sector_write_idx = 0;
			imu_sectors_filled   = 0;
			LOG_INF("QSPI flash: fresh start, capacity %u samples",
				IMU_SECTOR_COUNT * IMU_SECTOR_SAMPLES);
		}
	}

#if DT_NODE_HAS_STATUS(DT_NODELABEL(flash_vdd), okay)
	/* Domain boots ACTIVE so the QSPI NOR driver could probe and the
	 * metadata above could be read. Enabling runtime PM on it now, with
	 * no flash op in flight, suspends it right away (cuts the rail);
	 * from here on it's up only while the driver holds a claim. */
	pm_device_runtime_enable(flash_vdd_dev);
#endif

	k_thread_create(&imu_writer_thread, imu_writer_stack, IMU_WRITER_STACK_SIZE,
			imu_writer_fn, NULL, NULL, NULL,
			IMU_WRITER_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&imu_writer_thread, "imu_flash_wr");

	return 0;
}

void data_store_clear(void)
{
	k_mutex_lock(&env_mutex, K_FOREVER);
	nvs_clear(&nvs_store);
	/* Re-mount after clear */
	nvs_mount(&nvs_store);
	env_write_idx = 0;
	env_count     = 0;
	k_mutex_unlock(&env_mutex);

	k_mutex_lock(&imu_mutex, K_FOREVER);
	imu_active           = 0;
	imu_idx              = 0;
	imu_sector_write_idx = 0;
	imu_sectors_filled   = 0;
	k_mutex_unlock(&imu_mutex);

	LOG_INF("Storage cleared");
}

/* ── IMU flash ring ──────────────────────────────────────────── */

static void imu_save_meta(void)
{
	uint32_t meta[2] = { imu_sector_write_idx, imu_sectors_filled };

	nvs_write(&nvs_store, IMU_NVS_META_ID, meta, sizeof(meta));
}

/* Background drain: erase+write one completed chunk to flash, then
 * release its RAM buffer back to the reader. Runs at lower priority
 * than the IMU sampling thread so erase/write latency (~110ms/sector,
 * measured in samples/imu_flash_stream_test) never blocks sampling -
 * the two threads only ever hand off full buffers, never share one
 * while it's in use.
 */
static void imu_writer_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	while (1) {
		k_sem_take(&imu_chunk_ready, K_FOREVER);

		uint32_t idx   = imu_ready_idx;
		uint32_t count = imu_ready_count;

		if (imu_flash_dev) {
			off_t offset = (off_t)imu_sector_write_idx * IMU_SECTOR_BYTES;
			int rc = flash_erase(imu_flash_dev, offset, IMU_SECTOR_BYTES);

			if (rc) {
				LOG_ERR("IMU flash erase failed at 0x%lx (%d)",
					(long)offset, rc);
			} else {
				rc = flash_write(imu_flash_dev, offset, imu_chunk[idx],
						  count * sizeof(struct imu_sample));
				if (rc) {
					LOG_ERR("IMU flash write failed at 0x%lx (%d)",
						(long)offset, rc);
				}
			}

			if (!rc) {
				k_mutex_lock(&imu_mutex, K_FOREVER);
				imu_sector_write_idx =
					(imu_sector_write_idx + 1U) % IMU_SECTOR_COUNT;
				if (imu_sectors_filled < IMU_SECTOR_COUNT) {
					imu_sectors_filled++;
				}
				k_mutex_unlock(&imu_mutex);
				imu_save_meta();
			}
		}

		k_sem_give(imu_buf_free[idx]);
	}
}

/* Hand the active chunk to the writer and switch to the other one.
 * Blocks briefly if the writer hasn't finished draining that other
 * chunk yet (backpressure, same as imu_flash_stream_test's buf_free
 * gate) - normally a no-op since sampling a chunk takes far longer
 * than erasing+writing one.
 */
static void imu_flip_chunk(void)
{
	k_mutex_lock(&imu_mutex, K_FOREVER);
	uint32_t count = imu_idx;

	if (count == 0) {
		k_mutex_unlock(&imu_mutex);
		return;
	}

	int old_active = imu_active;

	imu_ready_idx   = old_active;
	imu_ready_count = count;
	imu_active     ^= 1;
	imu_idx         = 0;
	int new_active  = imu_active;
	k_mutex_unlock(&imu_mutex);

	k_sem_give(&imu_chunk_ready);

	if (k_sem_take(imu_buf_free[new_active], K_MSEC(200)) != 0) {
		LOG_WRN("IMU flash writer lagging - stalling for free buffer");
		k_sem_take(imu_buf_free[new_active], K_FOREVER);
	}
}

void data_store_imu_push(const struct imu_sample *s)
{
	k_mutex_lock(&imu_mutex, K_FOREVER);
	imu_chunk[imu_active][imu_idx++] = *s;
	bool full = (imu_idx == IMU_SECTOR_SAMPLES);
	k_mutex_unlock(&imu_mutex);

	if (full) {
		imu_flip_chunk();
	}
}

void data_store_imu_flush(void)
{
	imu_flip_chunk();
}

uint32_t data_store_imu_count(void)
{
	k_mutex_lock(&imu_mutex, K_FOREVER);
	uint32_t count = imu_sectors_filled * IMU_SECTOR_SAMPLES + imu_idx;
	k_mutex_unlock(&imu_mutex);
	return count;
}

uint32_t data_store_imu_read(uint32_t offset, struct imu_sample *out, uint32_t n)
{
	k_mutex_lock(&imu_mutex, K_FOREVER);

	uint32_t flushed = imu_sectors_filled * IMU_SECTOR_SAMPLES;
	uint32_t total    = flushed + imu_idx;

	if (offset >= total) {
		k_mutex_unlock(&imu_mutex);
		return 0;
	}
	if (n > total - offset) {
		n = total - offset;
	}

	/* Oldest surviving flushed sector (ring wraps at sector granularity,
	 * same "has it wrapped yet" logic as the old RAM ring / ENV NVS ring). */
	uint32_t oldest_sector = (imu_sectors_filled >= IMU_SECTOR_COUNT)
				  ? imu_sector_write_idx : 0U;

	uint32_t read = 0;

	while (read < n) {
		uint32_t logical = offset + read;

		if (logical < flushed) {
			uint32_t sector = (oldest_sector + logical / IMU_SECTOR_SAMPLES)
					   % IMU_SECTOR_COUNT;
			uint32_t slot   = logical % IMU_SECTOR_SAMPLES;
			off_t off = (off_t)sector * IMU_SECTOR_BYTES
				    + slot * sizeof(struct imu_sample);

			uint32_t want = MIN(n - read,
					     MIN(IMU_SECTOR_SAMPLES - slot, flushed - logical));

			int rc = flash_read(imu_flash_dev, off, &out[read],
					     want * sizeof(struct imu_sample));
			if (rc) {
				LOG_ERR("IMU flash read failed at 0x%lx (%d)", (long)off, rc);
				break;
			}
			read += want;
		} else {
			uint32_t slot = logical - flushed;

			out[read] = imu_chunk[imu_active][slot];
			read++;
		}
	}

	k_mutex_unlock(&imu_mutex);
	return read;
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

	/* Persist meta every ENV_META_WRITE_INTERVAL pushes, plus always on
	 * the very first one (establishes a baseline so the replay scan in
	 * data_store_init() has something to recover forward from, even if
	 * a reset happens before the first regular checkpoint). */
	if (env_write_idx == 1U || (env_write_idx % ENV_META_WRITE_INTERVAL) == 0U) {
		env_save_meta();
	}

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
