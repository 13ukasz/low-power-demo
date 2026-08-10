/*
 * Concurrency probe: does BMI270 sampling (I2C/TWIM) stall while a full
 * ping-pong buffer drains to QSPI flash (erase + write)?
 *
 * Reader thread (high prio) samples at a fixed period into buf[active].
 * On full, it hands the chunk to the writer thread (low prio) and flips
 * to the other buffer immediately - it never waits on flash directly
 * except via the buf_free semaphore, which should already be posted by
 * the time the buffer fills again (fill time >> erase+write time).
 *
 * Any k_sleep() overrun beyond the expected period during sampling means
 * something on this core stalled the reader - that's the failure mode
 * this sample is built to catch.
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(imu_flash_test, LOG_LEVEL_INF);

#define FLASH_NODE DT_NODELABEL(w25q128jv)

/* ── Sample format (16 bytes, matches main app's imu_sample) ────── */
struct imu_sample {
	uint32_t ts_ms;
	int16_t  ax, ay, az;
	int16_t  gx, gy, gz;
} __packed;

#define IMU_HZ            100U
#define PERIOD_MS         (1000U / IMU_HZ)
#define OVERRUN_MS        (PERIOD_MS * 2U)   /* flag if a cycle takes >2x period */

#define CHUNK_SAMPLES     256U                       /* 256*16B = 4096B = 1 sector */
#define CHUNK_BYTES       (CHUNK_SAMPLES * sizeof(struct imu_sample))
#define NUM_TEST_SECTORS  4U                         /* wrap region: 16KB of flash */
#define FLASH_BASE_OFFSET 0U

BUILD_ASSERT(sizeof(struct imu_sample) == 16, "sample size drifted");
BUILD_ASSERT(CHUNK_BYTES == 4096, "chunk must be exactly one flash sector");

/* ── Double buffer ───────────────────────────────────────────────── */
static struct imu_sample buf[2][CHUNK_SAMPLES];

static K_SEM_DEFINE(buf_free_0, 1, 1);
static K_SEM_DEFINE(buf_free_1, 1, 1);
static struct k_sem *buf_free[2] = { &buf_free_0, &buf_free_1 };

static K_SEM_DEFINE(chunk_ready, 0, 1);
static volatile int ready_idx = -1;

/* ── Shared stats (single writer per field, printed by writer thread) */
static volatile uint32_t total_samples;
static volatile uint32_t overrun_count;
static volatile uint32_t max_jitter_ms;
static volatile uint32_t stall_count;

/* ── Reader thread (BMI270 / I2C) ────────────────────────────────── */
#define READER_STACK_SIZE 1024
#define READER_PRIORITY   2

K_THREAD_STACK_DEFINE(reader_stack, READER_STACK_SIZE);
static struct k_thread reader_thread;

static const struct device *bmi270_dev;

static void reader_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	int active = 0;
	uint32_t idx = 0;
	int64_t last_ts = k_uptime_get();

	while (1) {
		k_sleep(K_MSEC(PERIOD_MS));

		int64_t now = k_uptime_get();
		int64_t delta = now - last_ts;

		last_ts = now;

		if (delta > OVERRUN_MS) {
			overrun_count++;
			if ((uint32_t)delta > max_jitter_ms) {
				max_jitter_ms = (uint32_t)delta;
			}
			LOG_WRN("cycle overrun: %lld ms (expected %u)", delta, PERIOD_MS);
		}

		struct sensor_value acc[3] = {0};
		struct sensor_value gyr[3] = {0};

		int rc = sensor_sample_fetch(bmi270_dev);

		if (rc == 0) {
			sensor_channel_get(bmi270_dev, SENSOR_CHAN_ACCEL_XYZ, acc);
			sensor_channel_get(bmi270_dev, SENSOR_CHAN_GYRO_XYZ, gyr);
		} else {
			LOG_WRN("fetch err %d", rc);
		}

		buf[active][idx++] = (struct imu_sample){
			.ts_ms = (uint32_t)now,
			.ax = (int16_t)acc[0].val1, .ay = (int16_t)acc[1].val1,
			.az = (int16_t)acc[2].val1,
			.gx = (int16_t)gyr[0].val1, .gy = (int16_t)gyr[1].val1,
			.gz = (int16_t)gyr[2].val1,
		};
		total_samples++;

		if (idx == CHUNK_SAMPLES) {
			ready_idx = active;
			k_sem_give(&chunk_ready);

			active ^= 1;
			idx = 0;

			/* Should already be free - writer had a whole chunk's
			 * worth of sampling time to drain the other buffer.
			 * Short timeout so a real stall shows up as a count
			 * instead of silently blocking forever.
			 */
			if (k_sem_take(buf_free[active], K_MSEC(PERIOD_MS)) != 0) {
				stall_count++;
				LOG_WRN("writer not done - reader stalling on buf %d", active);
				k_sem_take(buf_free[active], K_FOREVER);
			}
		}
	}
}

/* ── Writer thread (QSPI flash) ──────────────────────────────────── */
#define WRITER_STACK_SIZE 2048
#define WRITER_PRIORITY   5

K_THREAD_STACK_DEFINE(writer_stack, WRITER_STACK_SIZE);
static struct k_thread writer_thread;

static const struct device *flash_dev;

static void writer_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	uint32_t chunk_num = 0;

	while (1) {
		k_sem_take(&chunk_ready, K_FOREVER);
		int idx = ready_idx;

		off_t offset = FLASH_BASE_OFFSET
			       + (chunk_num % NUM_TEST_SECTORS) * CHUNK_BYTES;

		int64_t t0 = k_uptime_get();

		int rc = flash_erase(flash_dev, offset, CHUNK_BYTES);

		if (rc) {
			LOG_ERR("erase failed at 0x%lx: %d", (long)offset, rc);
		} else {
			rc = flash_write(flash_dev, offset, buf[idx], CHUNK_BYTES);
			if (rc) {
				LOG_ERR("write failed at 0x%lx: %d", (long)offset, rc);
			}
		}

		int64_t t1 = k_uptime_get();

		k_sem_give(buf_free[idx]);
		chunk_num++;

		LOG_INF("chunk %u -> 0x%05lx: erase+write %lld ms | "
			"samples=%u overruns=%u max_jitter=%ums stalls=%u",
			chunk_num, (long)offset, (t1 - t0),
			total_samples, overrun_count, max_jitter_ms, stall_count);
	}
}

/* ── Entry point ──────────────────────────────────────────────────── */

int main(void)
{
	bmi270_dev = DEVICE_DT_GET_ONE(bosch_bmi270);
	if (!device_is_ready(bmi270_dev)) {
		printk("BMI270 not ready\n");
		return -1;
	}

	flash_dev = DEVICE_DT_GET(FLASH_NODE);
	if (!device_is_ready(flash_dev)) {
		printk("QSPI flash not ready\n");
		return -1;
	}

	struct sensor_value scale = { .val1 = 4, .val2 = 0 };

	sensor_attr_set(bmi270_dev, SENSOR_CHAN_ACCEL_XYZ,
			SENSOR_ATTR_FULL_SCALE, &scale);
	scale.val1 = 500;
	sensor_attr_set(bmi270_dev, SENSOR_CHAN_GYRO_XYZ,
			SENSOR_ATTR_FULL_SCALE, &scale);

	struct sensor_value odr = { .val1 = IMU_HZ, .val2 = 0 };

	sensor_attr_set(bmi270_dev, SENSOR_CHAN_ACCEL_XYZ,
			SENSOR_ATTR_SAMPLING_FREQUENCY, &odr);
	sensor_attr_set(bmi270_dev, SENSOR_CHAN_GYRO_XYZ,
			SENSOR_ATTR_SAMPLING_FREQUENCY, &odr);

	printk("IMU->flash concurrency test: %u Hz, %u samples/chunk (%u B), "
	       "wrapping over %u sectors at flash offset 0x%x\n",
	       IMU_HZ, CHUNK_SAMPLES, CHUNK_BYTES, NUM_TEST_SECTORS, FLASH_BASE_OFFSET);

	k_thread_create(&reader_thread, reader_stack, READER_STACK_SIZE,
			reader_fn, NULL, NULL, NULL,
			READER_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&reader_thread, "imu_reader");

	k_thread_create(&writer_thread, writer_stack, WRITER_STACK_SIZE,
			writer_fn, NULL, NULL, NULL,
			WRITER_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&writer_thread, "flash_writer");

	while (1) {
		k_sleep(K_FOREVER);
	}

	return 0;
}
