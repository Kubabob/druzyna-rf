#pragma once

#include <stdbool.h>

#include "esp_err.h"

/* Coordinator only: broadcasts MSG_SOUND at CONFIG_SOUND_RATE_HZ as the CSI source. */
esp_err_t sounder_init(void);
void sounder_set_active(bool on);
