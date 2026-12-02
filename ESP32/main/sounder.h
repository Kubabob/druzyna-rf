#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* Coordinator only: broadcasts MSG_SOUND at CONFIG_SOUND_RATE_HZ as the CSI source. */
esp_err_t sounder_init(void);
void sounder_set_active(bool on);

/* Round-robin calibration: a non-coordinator sounds for a bounded time. */
void sounder_probe_start(uint32_t duration_s);
void sounder_probe_stop(void);
