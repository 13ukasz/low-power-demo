#pragma once

#include <stdint.h>

/* Initializes the BMI270 and starts its (initially blocked) capture thread. */
int bmi270_sensor_init(void);

void bmi270_sensor_set_odr(uint16_t hz);

/* Unblocks the capture thread; no-op if the device isn't ready. */
void bmi270_sensor_start(void);
