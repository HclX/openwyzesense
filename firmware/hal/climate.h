// On-board temperature & humidity sensor (Sensirion SHTC3 on wyze_climate).
// Two-phase non-blocking interface so the MCU can sleep in Standby during the ~15 ms sensor conversion.
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Whether the board has a climate sensor.
bool climate_present(void);

// Powers up the sensor and triggers one measurement. Returns the conversion wait time in ms (> 0),
// or 0 if no sensor is present or the start failed (the sensor is powered back off on failure).
uint32_t climate_start(void);

// Reads the completed measurement, checks CRC, and cuts power to the sensor.
// Returns true and fills centi_c (0.01 degC) and humidity (0..100 %) on success.
bool climate_finish(int16_t *centi_c, uint8_t *humidity);
