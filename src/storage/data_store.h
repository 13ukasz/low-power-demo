#pragma once

#include <stdint.h>
#include <stdbool.h>

/*
 * IMU sample — 16 bytes packed (little-endian, Cortex-M4).
 *
 * ax/ay/az: acceleration in mm/s² (1 LSB = 1 mm/s²).  Range ±32 m/s² (~3.3g).
 * gx/gy/gz: angular velocity in mrad/s (1 LSB = 1 mrad/s). Range ±32 rad/s (~1833 dps).
 */
struct imu_sample {
	uint32_t ts_ms;
	int16_t  ax, ay, az;
	int16_t  gx, gy, gz;
} __packed;

/*
 * ENV sample — 16 bytes packed.  (BME280: no gas sensor)
 *
 * temp_m_deg_c : milli-°C      (divide by 1000 → °C)
 * press_pa     : Pascals
 * hum_m_pct    : milli-%RH     (divide by 1000 → %RH)
 */
struct env_sample {
	uint32_t ts_ms;
	int32_t  temp_m_deg_c;
	uint32_t press_pa;
	uint32_t hum_m_pct;
} __packed;

/* Capacities */
#define ENV_NVS_MAX        64U   /* max ENV records kept in NVS */

int      data_store_init(void);
void     data_store_clear(void);

/*
 * IMU — external QSPI flash ring, double-buffered through RAM (2 x 256
 * samples, sector-granularity circular log). Survives reboot. On boards
 * without the external flash chip (e.g. nrf52840dk), falls back to the
 * two RAM buffers only — 512 samples, lost on reset, same as before.
 */
void     data_store_imu_push(const struct imu_sample *s);
uint32_t data_store_imu_count(void);
/* Read up to `n` samples starting at logical `offset` (0 = oldest).
 * Returns number of samples actually copied. */
uint32_t data_store_imu_read(uint32_t offset, struct imu_sample *out, uint32_t n);
/* Flush the current partially-filled RAM chunk to flash. Call when
 * capture stops so the tail (<256 samples) isn't stuck in RAM until
 * the next full chunk completes it. */
void     data_store_imu_flush(void);

/* ENV — NVS (persistent across reboots until data_store_clear) */
int      data_store_env_push(const struct env_sample *s);
uint32_t data_store_env_count(void);
/* Read up to `n` samples starting at logical `offset` (0 = oldest). */
uint32_t data_store_env_read(uint32_t offset, struct env_sample *out, uint32_t n);
